/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Internal to this repository: the Python module compiles src/capi in, and
 * the tests of the runner and the live engine go through it. It is not
 * installed and has no stable ABI.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* ABI version of this header and of the library that ships with it.
 * Bumped whenever a struct on this boundary changes shape, a function
 * changes signature, or an existing code space gains a meaning. The
 * structs here are solid, with no reserved tail, so a header from one
 * version used against a library from another produces wrong numbers
 * rather than a failed load -- compare LRVX_CAPI_ABI_VERSION against
 * lrvx_capi_abi_version() once at startup and refuse the mismatch.
 * 3: LrvxBar grew close_reason. 4: LrvxBookSnapshot grew has_bid and
 * has_ask. 5: LrvxSymbolContext grew last_touch_ns, LrvxEventTypeStatsRow
 * grew book_tops and LrvxStrategyCallbacks grew on_touch; the recorder
 * on_book_update byte gained 2 (top). 6: LrvxReaderStats grew
 * segments_skipped, segments_reordered, segments_interleaved and
 * segments_truncated. 7: LrvxReaderStats grew segments_unreadable. */
#define LRVX_CAPI_ABI_VERSION 7

/* ============================================================
 * Calling contract
 * ============================================================
 *
 * Handles. Every lrvx_*Handle is an opaque pointer owned by whoever
 * created it. Passing NULL where a handle is expected is safe on every
 * function on this page: the call does nothing and returns the value it
 * documents for failure -- 0 for the integer and floating-point returns,
 * NULL for handles and strings, an all-zero struct for the by-value
 * struct returns. It is not an error to destroy NULL either. Arguments
 * that are not handles -- strings, output buffers, arrays -- are checked
 * where the function says so and are otherwise required to be valid.
 *
 * Ownership. A function whose name ends in _create returns a handle the
 * caller owns and must pass to the matching _destroy.
 * lrvx_binary_log_recorder_hook_as_recorder returns a BORROWED handle: it
 * stays valid while the hook lives, it must not be destroyed, and calling
 * _destroy on it does nothing.
 * The name alone does not settle it: a handle-returning function whose
 * name does not end in _create says owned or borrowed in a comment on
 * its own declaration, and every such function carries one.
 *
 * Exceptions. None escape. The engine underneath is C++ and throws;
 * unwinding out of a frame with C linkage is undefined behaviour, so
 * every function on this page catches. A call that was stopped this way
 * returns its failure value and leaves a description behind:
 * lrvx_last_error_code() and lrvx_last_error_message() report it for the
 * calling thread.
 *
 * Threads. Handles are not synchronised. Two threads may use two
 * different handles freely; sharing one handle between threads is the
 * caller's problem to serialise. Results that a function stores for a
 * follow-up call belong to the handle, not to the calling thread, so the
 * pair may be split across threads.
 */

#ifdef __cplusplus
extern "C"
{
#endif

  // ============================================================
  // Opaque handles
  // ============================================================

  typedef void* LrvxStrategyHandle;
  typedef void* LrvxRegistryHandle;
  typedef void* LrvxBookHandle;
  typedef void* LrvxSimulatedExecutorHandle;
  typedef void* LrvxStreamingIndicatorHandle;
  typedef void* LrvxHistoryHandle;
  typedef void* LrvxDataWriterHandle;
  typedef void* LrvxDataReaderHandle;
  typedef void* LrvxBacktestResultHandle;
  typedef void* LrvxMergedTapeReaderHandle;
  typedef void* LrvxPartitionerHandle;
  typedef void* LrvxRiskManagerHandle;
  typedef void* LrvxKillSwitchHandle;
  typedef void* LrvxOrderValidatorHandle;
  typedef void* LrvxPnLTrackerHandle;
  typedef void* LrvxStorageSinkHandle;
  typedef void* LrvxMarketDataRecorderHandle;
  typedef void* LrvxBinaryLogRecorderHookHandle;
  typedef void* LrvxReplaySourceHandle;
  typedef void* LrvxExecutionListenerHandle;
  typedef void* LrvxExecutorHandle;
  typedef void* LrvxLiveEngineHandle;
  typedef void* LrvxRunnerHandle;
  typedef void* LrvxBacktestRunnerHandle;
  typedef void* LrvxTapeDiffHandle;
  typedef void* LrvxRunRecorderHandle;
  typedef void* LrvxRunReaderHandle;
  typedef void* LrvxFundingScheduleHandle;
  // ============================================================
  // Enums
  // ============================================================

  typedef enum
  {
    LRVX_SLIPPAGE_NONE = 0,
    LRVX_SLIPPAGE_FIXED_TICKS = 1,
    LRVX_SLIPPAGE_FIXED_BPS = 2,
    LRVX_SLIPPAGE_VOLUME_IMPACT = 3,
  } LrvxSlippageModel;

  typedef enum
  {
    LRVX_QUEUE_NONE = 0,
    LRVX_QUEUE_TOB = 1,
    LRVX_QUEUE_FULL = 2,
    LRVX_QUEUE_PRO_RATA = 3,
    LRVX_QUEUE_PRO_RATA_WITH_FIFO = 4,
  } LrvxQueueModel;

  // ============================================================
  // Flat event structs (C-compatible)
  // ============================================================

  typedef struct
  {
    uint32_t symbol;
    int64_t price_raw;
    int64_t quantity_raw;
    uint8_t is_buy;
    int64_t exchange_ts_ns;
  } LrvxTradeData;

  typedef struct
  {
    int64_t price_raw;
    int64_t quantity_raw;
  } LrvxBookLevel;

  typedef struct
  {
    int64_t bid_price_raw; /* a price only when has_bid is 1, else 0 */
    int64_t bid_qty_raw;   /* size at the best bid, 0 when the book cannot say */
    int64_t ask_price_raw; /* a price only when has_ask is 1, else 0 */
    int64_t ask_qty_raw;   /* size at the best ask, 0 when the book cannot say */
    int64_t mid_raw;       /* a price only when both flags are 1, else 0 */
    int64_t spread_raw;    /* a price only when both flags are 1, else 0 */
    uint8_t has_bid;       /* 1 when the bid side has a best level, at any price */
    uint8_t has_ask;       /* 1 when the ask side has a best level, at any price */
  } LrvxBookSnapshot;

  typedef struct
  {
    uint32_t symbol;
    int64_t exchange_ts_ns;
    LrvxBookSnapshot snapshot;
  } LrvxBookData;

  /* OHLC bar event, delivered to LrvxStrategyCallbacks.on_bar.
   * bar_type: 0=Time, 1=Tick, 2=Volume, 3=Renko, 4=Range, 5=HeikinAshi,
   *           6=BpsRange (mirrors lrvx::BarType in aggregator/bar.h).
   * bar_type_param: interval in NANOSECONDS for Time bars, tick count for
   *           Tick, the volume threshold / brick size / range size as a raw
   *           fixed-point value (1e-8 units, 0.5 = 50000000) for Volume,
   *           Renko and Range, and the bps size for BpsRange.
   * close_reason: 0=Threshold, 1=Gap, 2=Forced, 3=Warmup. */
  typedef struct
  {
    uint32_t symbol;
    uint8_t bar_type;
    uint8_t close_reason;
    uint8_t _pad[2];
    uint64_t bar_type_param;
    int64_t open_raw;
    int64_t high_raw;
    int64_t low_raw;
    int64_t close_raw;
    int64_t volume_raw;
    int64_t buy_volume_raw;
    int64_t trade_count_raw;
    int64_t start_time_ns;
    int64_t end_time_ns;
  } LrvxBarData;

  /* has_avg_entry_price is 0 when the position manager reports no cost basis
   * -- a flat position, or a manager that keeps none. avg_entry_price_raw is
   * then 0 and means nothing, and bindings surface the unrealized PnL built
   * on it as NaN rather than as the position's whole notional. The flag sits
   * in padding the struct already had, so the layout does not move. */
  /* book is the touch, which a TOP_OF_BOOK frame refreshes without an on_book
   * dispatch. last_update_ns stamps trades, depth frames and bars;
   * last_touch_ns stamps the touch itself, so the two can differ. */
  typedef struct
  {
    uint32_t symbol_id;
    uint8_t has_avg_entry_price;
    int64_t position_raw;
    int64_t avg_entry_price_raw;
    int64_t last_trade_price_raw;
    int64_t last_update_ns;
    LrvxBookSnapshot book;
    int64_t last_touch_ns;
  } LrvxSymbolContext;

  /* order_type here is the C++ lrvx::OrderType space (LIMIT=0, MARKET=1,
   * ...), the same space as LrvxOrder.type below. It is NOT the
   * LRVX_SIGNAL_TYPE_* space used by LrvxSignal.order_type. */
  typedef struct
  {
    uint64_t order_id;
    uint32_t symbol_id;
    uint8_t side;
    uint8_t order_type;
    uint8_t status;
    uint8_t _pad;
    int64_t fill_qty_raw;
    int64_t fill_price_raw;
    int64_t exchange_ts_ns;
    const char* reject_reason;
    int64_t queue_ahead_raw;
    int64_t queue_total_raw;
    int64_t submitted_at_ns;
    int64_t accepted_at_ns;
    int64_t first_fill_at_ns;
    int64_t last_fill_at_ns;
    int64_t canceled_at_ns;
    int64_t rejected_at_ns;
    int64_t triggered_at_ns;
    int64_t expired_at_ns;
    uint8_t is_maker;
    uint8_t market_position;
    int32_t distance_to_best_ticks;
    uint8_t _pad2[2];
  } LrvxOrderEventData;

  /* close_reason: 0=Threshold, 1=Gap, 2=Forced, 3=Warmup (mirrors
   * lrvx::BarCloseReason, and LrvxBarData::close_reason above). Added in
   * ABI version 3. */
  typedef struct
  {
    int64_t start_time_ns;
    int64_t end_time_ns;
    int64_t open_raw;
    int64_t high_raw;
    int64_t low_raw;
    int64_t close_raw;
    int64_t volume_raw;
    int64_t buy_volume_raw;
    uint32_t trade_count;
    uint8_t close_reason;
  } LrvxBar;

  typedef struct
  {
    uint64_t order_id;
    uint32_t symbol;
    uint8_t side;
    int64_t price_raw;
    int64_t quantity_raw;
    int64_t timestamp_ns;
  } LrvxFill;

  typedef struct
  {
    uint64_t totalTrades;
    uint64_t winningTrades;
    uint64_t losingTrades;
    uint64_t maxConsecutiveWins;
    uint64_t maxConsecutiveLosses;
    double initialCapital;
    double finalCapital;
    double totalPnl;
    double totalFees;
    double netPnl;
    double grossProfit;
    double grossLoss;
    double maxDrawdown;
    double maxDrawdownPct;
    double winRate;
    double profitFactor;
    double avgWin;
    double avgLoss;
    double avgWinLossRatio;
    double avgTradeDurationNs;
    double medianTradeDurationNs;
    double maxTradeDurationNs;
    double sharpeRatio;
    double sortinoRatio;
    double calmarRatio;
    double timeWeightedReturn;
    double returnPct;
    int64_t startTimeNs;
    int64_t endTimeNs;
    uint64_t optionQuoteCount;
    uint64_t poolStateCount;
  } LrvxBacktestStats;

  typedef struct
  {
    int64_t timestamp_ns;
    double equity;
    double drawdown_pct;
  } LrvxEquityPoint;

  typedef struct
  {
    uint32_t symbol;
    uint8_t side;
    double entry_price;
    double exit_price;
    double quantity;
    int64_t entry_time_ns;
    int64_t exit_time_ns;
    double pnl;
    double fee;
  } LrvxBacktestTrade;

  /* A position still open at the end of the run. side: 0 = long, 1 = short,
   * as LrvxBacktestTrade. quantity is absolute, entry_price the average
   * entry; unrealized_pnl is (mark - entry) * quantity for a long and
   * (entry - mark) * quantity for a short, with no exit fee. */
  typedef struct
  {
    uint32_t symbol;
    uint8_t side;
    double quantity;
    double entry_price;
    double mark_price;
    double unrealized_pnl;
  } LrvxBacktestOpenPosition;

  typedef struct
  {
    uint8_t success;
    uint64_t segments_merged;
    uint64_t events_written;
    uint64_t bytes_written;
  } LrvxMergeResult;

  typedef struct
  {
    uint8_t success;
    uint32_t segments_created;
    uint64_t events_written;
  } LrvxSplitResult;

  typedef struct
  {
    uint8_t success;
    uint64_t events_exported;
    uint64_t bytes_written;
  } LrvxExportResult;

  typedef struct
  {
    uint8_t valid;
    uint8_t header_valid;
    uint64_t reported_event_count;
    uint64_t actual_event_count;
    uint8_t has_index;
    uint8_t index_valid;
    uint64_t trades_found;
    uint64_t book_updates_found;
    uint32_t crc_errors;
    uint32_t timestamp_anomalies;
  } LrvxSegmentValidation;

  typedef struct
  {
    uint8_t valid;
    uint32_t total_segments;
    uint32_t valid_segments;
    uint32_t corrupted_segments;
    uint64_t total_events;
    uint64_t total_bytes;
    int64_t first_timestamp;
    int64_t last_timestamp;
  } LrvxDatasetValidation;

  typedef struct
  {
    uint64_t files_read;
    uint64_t events_read;
    uint64_t trades_read;
    uint64_t book_updates_read;
    uint64_t bytes_read;
    uint64_t crc_errors;
    // Events discarded because they arrived past the reorder window. Always 0
    // when the reader was created with strict ordering (it raises instead).
    uint64_t late_dropped;
    // Frames whose record type this build does not know. The tape format is
    // additive, so they are stepped over rather than ending the read.
    uint64_t unknown_frames_skipped;
    // Segments not decoded at all because their proven time bounds lie
    // outside the reader's [from_ns, to_ns] (skip_segments_by_time).
    uint64_t segments_skipped;
    // Segments visited at a different position than their file name gives
    // them (order_segments_by_time).
    uint64_t segments_reordered;
    // Segments whose events were merged with another segment's because their
    // time ranges overlap.
    uint64_t segments_interleaved;
    // Segments whose read stopped early on data that cannot be decoded (a
    // compressed block that fails to decompress or has a bad header, an
    // uncompressed frame claiming more than 10 MiB). The rest of such a
    // segment is not delivered; the read goes on with the next segment.
    uint64_t segments_truncated;
    // Segment files left out because they cannot be opened or do not start
    // with a valid segment header (a file of 0 bytes included).
    uint64_t segments_unreadable;
  } LrvxReaderStats;

  typedef struct
  {
    int64_t exchange_ts_ns;
    int64_t recv_ts_ns;
    int64_t price_raw;
    int64_t qty_raw;
    uint64_t trade_id;
    uint32_t symbol_id;
    uint8_t side;
  } LrvxTradeRecord;

  typedef struct
  {
    int64_t exchange_ts_ns;
    int64_t recv_ts_ns;
    int64_t seq;
    int64_t bid_price_raw;
    int64_t bid_qty_raw;
    int64_t ask_price_raw;
    int64_t ask_qty_raw;
    uint32_t symbol_id;
    uint8_t event_type;
  } LrvxBBO;

  typedef struct
  {
    int64_t exchange_ts_ns;
    int64_t recv_ts_ns;
    int64_t seq;
    uint64_t level_offset;
    uint32_t symbol_id;
    uint16_t bid_count;
    uint16_t ask_count;
    uint8_t event_type;
  } LrvxBookUpdateHeader;

  typedef struct
  {
    int64_t price_raw;
    int64_t qty_raw;
    uint8_t side;
  } LrvxLevel;

  typedef struct
  {
    uint64_t bytes_written;
    uint64_t events_written;
    uint64_t segments_created;
    uint64_t trades_written;
  } LrvxWriterStats;

  /* order_type uses the LRVX_SIGNAL_TYPE_* codes below on every path
   * that fills this struct (strategy signals, and the risk-manager /
   * kill-switch / order-validator / PnL-tracker callbacks). It is NOT
   * the C++ lrvx::OrderType enum, whose LIMIT and MARKET are swapped
   * relative to these codes. */
  typedef struct
  {
    uint64_t order_id;
    uint32_t symbol;
    uint8_t side;
    uint8_t order_type;
    double price;
    double quantity;
    double trigger_price;
    double trailing_offset;
    int32_t trailing_bps;
    double new_price;
    double new_quantity;
    double range_lower;
    double range_upper;
    double liquidity;
    /* What LrvxOrder.time_in_force and LrvxOrder.flags hold for the order the
     * signal places. 0 on a signal that places none. */
    uint8_t time_in_force;
    uint8_t flags;
  } LrvxSignal;

/* LRVX_SIGNAL_TYPE_* is the code space used ONLY by LrvxSignal.order_type
 * (see the comment above LrvxSignal). It swaps LIMIT and MARKET relative
 * to the C++ lrvx::OrderType enum (include/lrvx/common.h), which is the
 * space every other order_type / type field on this page uses (LrvxOrder,
 * LrvxOrderEventData, and the order_type parameter of
 * lrvx_simulated_executor_submit_order[_ex]). Do not reuse these codes to
 * decode any of those. include/lrvx/capi/order_type_names.hpp carries the
 * canonical string tables for both spaces. */
#define LRVX_SIGNAL_TYPE_MARKET 0
#define LRVX_SIGNAL_TYPE_LIMIT 1
#define LRVX_SIGNAL_TYPE_STOP_MARKET 2
#define LRVX_SIGNAL_TYPE_STOP_LIMIT 3
#define LRVX_SIGNAL_TYPE_TAKE_PROFIT_MARKET 4
#define LRVX_SIGNAL_TYPE_TAKE_PROFIT_LIMIT 5
#define LRVX_SIGNAL_TYPE_TRAILING_STOP 6
#define LRVX_SIGNAL_TYPE_CANCEL 7
#define LRVX_SIGNAL_TYPE_CANCEL_ALL 8
#define LRVX_SIGNAL_TYPE_MODIFY 9
#define LRVX_SIGNAL_TYPE_ICEBERG 10
#define LRVX_SIGNAL_TYPE_OCO 11
/* The liquidity pair acts on an AMM pool rather than on an order book, so
 * `price` and `quantity` on the signal carry nothing for these two codes --
 * the range and the position size are on `range_lower` / `range_upper` /
 * `liquidity` instead. A pre-trade gate that filters on notional will wave
 * these through regardless: check the code first, then read the right
 * fields. Before the codes existed all three fell into the switch default
 * and arrived as LRVX_SIGNAL_TYPE_MARKET with every field zero, which no
 * gate could tell from a real market order. */
#define LRVX_SIGNAL_TYPE_PROVIDE_LIQUIDITY 12
#define LRVX_SIGNAL_TYPE_WITHDRAW_LIQUIDITY 13

  typedef struct
  {
    uint8_t type;
    uint8_t _pad[3];
    int64_t timestamp_ns;
    uint32_t trade_symbol;
    uint8_t trade_is_buy;
    uint8_t _pad2[3];
    int64_t trade_price_raw;
    int64_t trade_quantity_raw;
    uint32_t book_symbol;
    uint32_t n_bids;
    uint32_t n_asks;
    uint32_t _pad3;
    const LrvxBookLevel* bids;
    const LrvxBookLevel* asks;
  } LrvxReplayEvent;

  /* type is the C++ lrvx::OrderType space (LIMIT=0, MARKET=1, ...,
   * ICEBERG=7), the same space as LrvxOrderEventData.order_type above.
   * It is NOT the LRVX_SIGNAL_TYPE_* space used by LrvxSignal.order_type
   * a few lines up in this file. */
  typedef struct
  {
    uint64_t id;
    uint64_t client_order_id;
    uint32_t symbol;
    uint16_t strategy_id;
    uint16_t order_tag;
    uint8_t side;
    uint8_t type;
    uint8_t time_in_force;
    uint8_t flags;
    int64_t price_raw;
    int64_t quantity_raw;
    int64_t filled_quantity_raw;
    int64_t trigger_price_raw;
    int64_t trailing_offset_raw;
    int64_t created_at_ns;
    int64_t exchange_ts_ns;
  } LrvxOrder;

  typedef struct
  {
    uint8_t supports_stop_market;
    uint8_t supports_stop_limit;
    uint8_t supports_take_profit_market;
    uint8_t supports_take_profit_limit;
    uint8_t supports_trailing_stop;
    uint8_t supports_iceberg;
    uint8_t supports_oco;
    uint8_t supports_gtc;
    uint8_t supports_ioc;
    uint8_t supports_fok;
    uint8_t supports_gtd;
    uint8_t supports_post_only;
    uint8_t supports_reduce_only;
    uint8_t supports_close_position;
    // Native batch submit behind IOrderExecutor::submitOrders. Takes a pad
    // byte, so the struct layout is unchanged.
    uint8_t supports_batch_submit;
    uint8_t _pad[1];
  } LrvxExchangeCapabilities;

  typedef struct
  {
    uint8_t mode;
    uint64_t train_size;
    uint64_t test_size;
    uint64_t step;
    uint64_t min_train_size;
  } LrvxWalkForwardConfig;

  typedef struct
  {
    uint64_t fold_index;
    uint64_t train_start_bar;
    uint64_t train_end_bar;
    uint64_t test_start_bar;
    uint64_t test_end_bar;
    int64_t train_start_ns;
    int64_t train_end_ns;
    int64_t test_start_ns;
    int64_t test_end_ns;
    LrvxBacktestStats train_stats;
    LrvxBacktestStats test_stats;
  } LrvxWalkForwardFold;

  // ============================================================
  // Callback function pointer types
  // ============================================================

  typedef void (*LrvxOnTradeCallback)(void*, const LrvxSymbolContext*, const LrvxTradeData*);
  typedef void (*LrvxOnBookCallback)(void*, const LrvxSymbolContext*, const LrvxBookData*);
  typedef void (*LrvxOnBarCallback)(void*, const LrvxSymbolContext*, const LrvxBarData*);
  typedef void (*LrvxOnFillCallback)(void*, const LrvxSymbolContext*, const LrvxOrderEventData*);
  typedef void (*LrvxOnOrderUpdateCallback)(void*, const LrvxSymbolContext*, const LrvxOrderEventData*);
  typedef void (*LrvxOnStartCallback)(void*);
  typedef void (*LrvxOnStopCallback)(void*);
  typedef void (*LrvxOnQueuePositionChangeCallback)(void*, const LrvxSymbolContext*, const LrvxOrderEventData*);
  typedef void (*LrvxOnMarketPositionChangeCallback)(void*, const LrvxSymbolContext*, const LrvxOrderEventData*);
  typedef void (*LrvxOnTouchCallback)(void*, const LrvxSymbolContext*, const LrvxBookData*);
  typedef void (*LrvxOnSignalCallback)(void*, const LrvxSignal*);
  typedef uint8_t (*LrvxRiskManagerAllowFn)(void*, const LrvxSignal*);
  typedef uint8_t (*LrvxKillSwitchCheckFn)(void*, const LrvxSignal*);
  typedef uint8_t (*LrvxOrderValidatorValidateFn)(void*, const LrvxSignal*);
  typedef void (*LrvxLogCallback)(void*, int32_t, const char*);
  typedef void (*LrvxPnLTrackerOnSignalFn)(void*, const LrvxSignal*);
  typedef void (*LrvxStorageSinkStoreFn)(void*, const LrvxSignal*);
  typedef void (*LrvxRecorderOnTradeFn)(void*, const LrvxTradeData*);
  typedef void (*LrvxRecorderOnBookUpdateFn)(void*, uint32_t, uint8_t, const LrvxBookLevel*, uint32_t, const LrvxBookLevel*, uint32_t, int64_t);
  typedef void (*LrvxRecorderLifecycleFn)(void*);
  typedef uint8_t (*LrvxReplaySourceNextFn)(void*, LrvxReplayEvent*);
  typedef uint8_t (*LrvxReplaySourceSeekFn)(void*, int64_t);
  typedef void (*LrvxReplaySourceLifecycleFn)(void*);
  typedef void (*LrvxExecListenerOnOrderFn)(void*, const LrvxOrder*);
  typedef void (*LrvxExecListenerOnPartialFillFn)(void*, const LrvxOrder*, int64_t);
  typedef void (*LrvxExecListenerOnRejectedFn)(void*, const LrvxOrder*, const char*);
  typedef void (*LrvxExecListenerOnReplacedFn)(void*, const LrvxOrder*, const LrvxOrder*);
  typedef void (*LrvxExecListenerOnTrailingUpdateFn)(void*, const LrvxOrder*, int64_t);
  typedef void (*LrvxExecListenerOnQueuePositionChangeFn)(void*, const LrvxOrder*, int64_t, int64_t);
  typedef void (*LrvxExecListenerOnMarketPositionChangeFn)(void*, const LrvxOrder*, uint8_t, int32_t);
  typedef void (*LrvxExecListenerOnReplaceSubmittedFn)(void*, const LrvxOrder*, const LrvxOrder*);
  typedef void (*LrvxExecListenerOnReplaceAcceptedFn)(void*, const LrvxOrder*, const LrvxOrder*);
  typedef void (*LrvxExecListenerOnReplaceRejectedFn)(void*, const LrvxOrder*, const LrvxOrder*, const char*);
  typedef void (*LrvxExecutorSubmitFn)(void*, const LrvxOrder*);
  typedef void (*LrvxExecutorCancelFn)(void*, uint64_t);
  typedef void (*LrvxExecutorCancelAllFn)(void*, uint32_t);
  typedef void (*LrvxExecutorReplaceFn)(void*, uint64_t, const LrvxOrder*);
  // The two legs carry different ids: the first the id of the strategy's OCO
  // signal, the second one the runner assigns from its own block, counted
  // from 0x1FFFFF00000001, which no strategy's ids reach. Either id names its
  // leg in a later cancel or replace.
  typedef void (*LrvxExecutorSubmitOCOFn)(void*, const LrvxOrder*, const LrvxOrder*);
  typedef void (*LrvxExecutorCapabilitiesFn)(void*, LrvxExchangeCapabilities*);
  typedef void (*LrvxExecutorLifecycleFn)(void*);
  typedef LrvxStrategyHandle (*LrvxWalkForwardFactoryFn)(void*, uint64_t);

  // ============================================================
  // Callback bundles
  // ============================================================

  typedef struct
  {
    LrvxOnTradeCallback on_trade;
    LrvxOnBookCallback on_book;
    LrvxOnBarCallback on_bar;
    LrvxOnStartCallback on_start;
    LrvxOnStopCallback on_stop;
    LrvxOnFillCallback on_fill;
    LrvxOnOrderUpdateCallback on_order_update;
    LrvxOnQueuePositionChangeCallback on_queue_position_change;
    LrvxOnMarketPositionChangeCallback on_market_position_change;
    void* user_data;
    /* The touch changed: a top-of-book frame, or a depth frame after on_book.
     * book->snapshot is the new touch. After user_data so the slots above
     * keep their offsets. */
    LrvxOnTouchCallback on_touch;
  } LrvxStrategyCallbacks;

  typedef struct
  {
    LrvxRiskManagerAllowFn allow;
    void* user_data;
  } LrvxRiskManagerCallbacks;

  typedef struct
  {
    LrvxKillSwitchCheckFn check;
    void* user_data;
  } LrvxKillSwitchCallbacks;

  typedef struct
  {
    LrvxOrderValidatorValidateFn validate;
    void* user_data;
  } LrvxOrderValidatorCallbacks;

  typedef struct
  {
    LrvxPnLTrackerOnSignalFn on_signal;
    void* user_data;
  } LrvxPnLTrackerCallbacks;

  typedef struct
  {
    LrvxStorageSinkStoreFn store;
    void* user_data;
  } LrvxStorageSinkCallbacks;

  typedef struct
  {
    LrvxRecorderOnTradeFn on_trade;
    LrvxRecorderOnBookUpdateFn on_book_update;
    LrvxRecorderLifecycleFn on_start;
    LrvxRecorderLifecycleFn on_stop;
    void* user_data;
  } LrvxMarketDataRecorderCallbacks;

  typedef struct
  {
    LrvxReplaySourceLifecycleFn on_start;
    LrvxReplaySourceLifecycleFn on_stop;
    LrvxReplaySourceSeekFn seek_to;
    LrvxReplaySourceNextFn next;
    void* user_data;
  } LrvxReplaySourceCallbacks;

  typedef struct
  {
    LrvxExecListenerOnOrderFn on_submitted;
    LrvxExecListenerOnOrderFn on_accepted;
    LrvxExecListenerOnPartialFillFn on_partially_filled;
    LrvxExecListenerOnOrderFn on_filled;
    LrvxExecListenerOnOrderFn on_pending_cancel;
    LrvxExecListenerOnOrderFn on_canceled;
    LrvxExecListenerOnOrderFn on_expired;
    LrvxExecListenerOnRejectedFn on_rejected;
    LrvxExecListenerOnReplacedFn on_replaced;
    LrvxExecListenerOnOrderFn on_pending_trigger;
    LrvxExecListenerOnOrderFn on_triggered;
    LrvxExecListenerOnTrailingUpdateFn on_trailing_stop_updated;
    LrvxExecListenerOnQueuePositionChangeFn on_queue_position_change;
    LrvxExecListenerOnMarketPositionChangeFn on_market_position_change;
    LrvxExecListenerOnReplaceSubmittedFn on_replace_submitted;
    LrvxExecListenerOnReplaceAcceptedFn on_replace_accepted;
    LrvxExecListenerOnReplaceRejectedFn on_replace_rejected;
    void* user_data;
  } LrvxExecutionListenerCallbacks;

  typedef struct
  {
    LrvxExecutorSubmitFn submit;
    LrvxExecutorCancelFn cancel;
    LrvxExecutorCancelAllFn cancel_all;
    LrvxExecutorReplaceFn replace;
    LrvxExecutorSubmitOCOFn submit_oco;
    LrvxExecutorCapabilitiesFn capabilities;
    LrvxExecutorLifecycleFn on_start;
    LrvxExecutorLifecycleFn on_stop;
    void* user_data;
  } LrvxExecutorCallbacks;

  // ============================================================
  // Fixed-point conversion helpers
  // ============================================================

  int64_t lrvx_price_from_double(double value);
  double lrvx_price_to_double(int64_t raw);
  int64_t lrvx_quantity_from_double(double value);
  double lrvx_quantity_to_double(int64_t raw);

  // ============================================================
  // Backtest Slippage
  // ============================================================

  // `model` is 0 (none), 1 (fixed_ticks), 2 (fixed_bps) or 3 (volume_impact).
  // Any other code is refused by both setters: the executor keeps its
  // previous profile and lrvx_last_error_code() reports the error.
  void lrvx_simulated_executor_set_default_slippage(LrvxSimulatedExecutorHandle executor,
                                                    int32_t model, int32_t ticks, double tick_size,
                                                    double bps, double impact_coeff);
  void lrvx_simulated_executor_set_symbol_slippage(LrvxSimulatedExecutorHandle executor,
                                                   uint32_t symbol, int32_t model, int32_t ticks,
                                                   double tick_size, double bps, double impact_coeff);
  void lrvx_simulated_executor_set_queue_model(LrvxSimulatedExecutorHandle executor, int32_t model,
                                               uint32_t depth);
  void lrvx_simulated_executor_on_trade_qty(LrvxSimulatedExecutorHandle executor, uint32_t symbol,
                                            double price, double quantity, uint8_t is_buy);
  void lrvx_simulated_executor_on_best_levels(LrvxSimulatedExecutorHandle executor, uint32_t symbol,
                                              double bid_price, double bid_qty, double ask_price,
                                              double ask_qty);
  void lrvx_simulated_executor_on_book_snapshot(LrvxSimulatedExecutorHandle executor,
                                                uint32_t symbol, const double* bid_prices,
                                                const double* bid_qtys, uint32_t n_bids,
                                                const double* ask_prices, const double* ask_qtys,
                                                uint32_t n_asks);
  void lrvx_simulated_executor_on_top_of_book(LrvxSimulatedExecutorHandle executor, uint32_t symbol,
                                              uint8_t has_bid, double bid_price, double bid_qty,
                                              uint8_t has_ask, double ask_price, double ask_qty);
  LrvxBacktestResultHandle lrvx_backtest_result_create(double initial_capital, double fee_rate,
                                                       uint8_t use_percentage_fee,
                                                       double fixed_fee_per_trade,
                                                       double risk_free_rate,
                                                       double annualization_factor);
  void lrvx_backtest_result_destroy(LrvxBacktestResultHandle result);
  void lrvx_backtest_result_record_fill(LrvxBacktestResultHandle result, uint64_t order_id,
                                        uint32_t symbol, uint8_t side, double price, double quantity,
                                        int64_t timestamp_ns);
  void lrvx_backtest_result_stats(LrvxBacktestResultHandle result, LrvxBacktestStats* out);
  uint32_t lrvx_backtest_result_equity_curve(LrvxBacktestResultHandle result,
                                             LrvxEquityPoint* points_out, uint32_t max_points);
  uint8_t lrvx_backtest_result_write_equity_curve_csv(LrvxBacktestResultHandle result,
                                                      const char* path);
  uint32_t lrvx_backtest_result_trades(LrvxBacktestResultHandle result,
                                       LrvxBacktestTrade* trades_out, uint32_t max_trades);
  /* The price an open position in `symbol` is valued at; the last call
   * wins. A symbol never marked is valued at its last fill. A runner's
   * result (lrvx_backtest_runner_take_result) is already marked at the last
   * price the run replayed per symbol: a bar's close on bar replay, the last
   * trade on tick replay. */
  void lrvx_backtest_result_mark_price(LrvxBacktestResultHandle result, uint32_t symbol,
                                       double price);
  /* Sum of the open positions' unrealized_pnl. LrvxBacktestStats leaves it
   * out: net_pnl, final_capital and return_pct stay the closed trades'. */
  double lrvx_backtest_result_unrealized_pnl(LrvxBacktestResultHandle result);
  /* initial_capital + net_pnl + lrvx_backtest_result_unrealized_pnl. */
  double lrvx_backtest_result_final_equity(LrvxBacktestResultHandle result);
  /* Returns the number of open positions. If positions_out is non-NULL,
   * writes up to max_positions entries, ascending symbol id, and returns
   * the number written. */
  uint32_t lrvx_backtest_result_open_positions(LrvxBacktestResultHandle result,
                                               LrvxBacktestOpenPosition* positions_out,
                                               uint32_t max_positions);

  // ============================================================
  // Backtestrunner Replay
  // ============================================================

  LrvxBacktestRunnerHandle lrvx_backtest_runner_create(LrvxRegistryHandle registry, double fee_rate,
                                                       double initial_capital);
  void lrvx_backtest_runner_destroy(LrvxBacktestRunnerHandle runner);
  void lrvx_backtest_runner_set_strategy(LrvxBacktestRunnerHandle runner,
                                         LrvxStrategyHandle strategy);
  // run_csv, run_ohlcv and run_bars take a registered symbol's name; NULL or
  // "" means the registry's first symbol. A name the registry does not hold
  // is an error: they return 0, replay nothing, and lrvx_last_error_message
  // names it. Every run_* returns 1 on success and 0 on failure with the
  // reason there.
  int lrvx_backtest_runner_run_csv(LrvxBacktestRunnerHandle runner, const char* path,
                                   const char* symbol, LrvxBacktestStats* stats_out);
  int lrvx_backtest_runner_run_tape(LrvxBacktestRunnerHandle runner, const char* tape_dir,
                                    LrvxBacktestStats* stats_out);
  int lrvx_backtest_runner_run_tapes(LrvxBacktestRunnerHandle runner, const char* const* tape_dirs,
                                     uint32_t n_dirs, LrvxBacktestStats* stats_out);
  int lrvx_backtest_runner_run_ohlcv(LrvxBacktestRunnerHandle runner, const int64_t* timestamps_ns,
                                     const double* close_prices, uint32_t n, const char* symbol,
                                     LrvxBacktestStats* stats_out);
  int lrvx_backtest_runner_run_bars(LrvxBacktestRunnerHandle runner, const int64_t* start_time_ns,
                                    const int64_t* end_time_ns, const double* open,
                                    const double* high, const double* low, const double* close,
                                    const double* volume, uint32_t n, const char* symbol,
                                    uint8_t bar_type, uint64_t bar_type_param,
                                    LrvxBacktestStats* stats_out);
  int lrvx_backtest_runner_run_replay_source(LrvxBacktestRunnerHandle runner,
                                             LrvxReplaySourceHandle source,
                                             LrvxBacktestStats* stats_out);
  /* Owned: a snapshot of the last run, detached from the runner. The
   * caller destroys it with lrvx_backtest_result_destroy; the runner may
   * be destroyed first. NULL when no run has finished yet. */
  LrvxBacktestResultHandle lrvx_backtest_runner_take_result(LrvxBacktestRunnerHandle runner);
  void lrvx_backtest_runner_set_risk_manager(LrvxBacktestRunnerHandle runner,
                                             LrvxRiskManagerHandle rm);
  void lrvx_backtest_runner_set_kill_switch(LrvxBacktestRunnerHandle runner, LrvxKillSwitchHandle ks);
  void lrvx_backtest_runner_set_order_validator(LrvxBacktestRunnerHandle runner,
                                                LrvxOrderValidatorHandle ov);

  // ============================================================
  // Bar Aggregation
  // ============================================================

  uint32_t lrvx_aggregate_time_bars(const int64_t* timestamps, const double* prices,
                                    const double* quantities, const uint8_t* is_buy, size_t len,
                                    double interval_seconds, LrvxBar* bars_out, uint32_t max_bars);

  // ============================================================
  // Binary Log Recorder Hook
  // ============================================================

  LrvxBinaryLogRecorderHookHandle lrvx_binary_log_recorder_hook_create(const char* output_dir,
                                                                       uint64_t max_segment_mb,
                                                                       uint8_t exchange_id,
                                                                       uint8_t compression);
  LrvxBinaryLogRecorderHookHandle lrvx_binary_log_recorder_hook_create_ex(const char* output_dir,
                                                                          uint64_t max_segment_mb,
                                                                          uint8_t exchange_id,
                                                                          uint8_t compression,
                                                                          const char* exchange_name,
                                                                          const char* instrument_type);
  void lrvx_binary_log_recorder_hook_destroy(LrvxBinaryLogRecorderHookHandle hook);
  /* Borrowed: a view of a member of the hook. It stays valid while the
   * hook lives and must not be passed to lrvx_market_data_recorder_destroy,
   * which is a no-op on it. */
  LrvxMarketDataRecorderHandle lrvx_binary_log_recorder_hook_as_recorder(LrvxBinaryLogRecorderHookHandle hook);
  void lrvx_binary_log_recorder_hook_add_symbol(LrvxBinaryLogRecorderHookHandle hook,
                                                uint32_t symbol_id, const char* name,
                                                const char* base, const char* quote,
                                                int8_t price_precision, int8_t qty_precision);
  void lrvx_binary_log_recorder_hook_flush(LrvxBinaryLogRecorderHookHandle hook);
  LrvxWriterStats lrvx_binary_log_recorder_hook_stats(LrvxBinaryLogRecorderHookHandle hook);
  /* Events that did not reach the disk: those the writer refused, and at
   * least 1 when a segment or metadata.json could not be written for another
   * reason. The whole answer is there once the recorder has stopped. */
  uint64_t lrvx_binary_log_recorder_hook_errors(LrvxBinaryLogRecorderHookHandle hook);

  // ============================================================
  // Context Queries
  // ============================================================

  int64_t lrvx_position_raw(LrvxStrategyHandle s, uint32_t symbol);
  /* The quote accessors below answer from the touch — the same top the
   * LrvxBookSnapshot in every callback carries — so they also follow
   * TOP_OF_BOOK frames the depth book ignores. */
  int64_t lrvx_best_bid_raw(LrvxStrategyHandle s, uint32_t symbol);
  int64_t lrvx_best_ask_raw(LrvxStrategyHandle s, uint32_t symbol);
  int64_t lrvx_mid_price_raw(LrvxStrategyHandle s, uint32_t symbol);

  /* The _opt trio answers the question the three above cannot: they return 0
   * both when the side is empty and when the best quote is a price of exactly
   * 0.0, and a book quoting through zero reaches that price. Here the return
   * value is the presence flag -- 1 with the raw price written to price_out,
   * 0 with price_out untouched -- so "no quote" has its own answer. price_out
   * may be NULL when only the flag is wanted. The three int64_t forms above
   * are unchanged and stay for callers that cannot see below zero. */
  uint8_t lrvx_best_bid_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out);
  uint8_t lrvx_best_ask_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out);
  uint8_t lrvx_mid_price_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out);

  /* The position facts of a symbol, as the strategy's context holds them in
   * the current callback. lrvx_entry_price_raw_opt answers the quantity-
   * weighted average entry of the open position: an add moves it, a partial
   * close leaves it, a fill that flips the position sets it to that fill's
   * price. Returns 1 with the raw price written to price_out (which may be
   * NULL), or 0 with price_out untouched when the position is flat.
   * lrvx_bars_in_position answers how many bar callbacks the strategy has
   * received while holding the current position, the bar on which it is
   * first seen counting as 1; 0 when flat, and 1 again on the first bar after
   * a flip. Neither changes anything, so asking twice in one callback gives
   * the same answer. A NULL strategy returns 0 with code 1. */
  uint8_t lrvx_entry_price_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out);
  uint32_t lrvx_bars_in_position(LrvxStrategyHandle s, uint32_t symbol);
  void lrvx_get_symbol_context(LrvxStrategyHandle s, uint32_t symbol, LrvxSymbolContext* out);

  // ============================================================
  // Data Reader
  // ============================================================

  LrvxDataReaderHandle lrvx_data_reader_create(const char* data_dir);
  void lrvx_data_reader_destroy(LrvxDataReaderHandle reader);
  uint64_t lrvx_data_reader_count(LrvxDataReaderHandle reader);

  // ============================================================
  // Data Writer
  // ============================================================

  // max_segment_mb 0 is the 256 MB default, here and in
  // lrvx_binary_log_recorder_hook_create(_ex). A value above 17592186044415,
  // whose size in bytes does not fit in 64 bits, is refused by all three:
  // NULL, with the reason in lrvx_last_error_message.
  LrvxDataWriterHandle lrvx_data_writer_create(const char* output_dir, uint64_t max_segment_mb,
                                               uint8_t exchange_id);
  void lrvx_data_writer_destroy(LrvxDataWriterHandle writer);
  uint8_t lrvx_data_writer_write_trade(LrvxDataWriterHandle writer, int64_t exchange_ts_ns,
                                       int64_t recv_ts_ns, double price, double qty,
                                       uint64_t trade_id, uint32_t symbol_id, uint8_t side);
  void lrvx_data_writer_flush(LrvxDataWriterHandle writer);
  void lrvx_data_writer_close(LrvxDataWriterHandle writer);

  // ============================================================
  // Datareader
  // ============================================================

  uint64_t lrvx_data_reader_read_trades(LrvxDataReaderHandle reader, LrvxTradeRecord* trades_out,
                                        uint64_t max_trades);

  // ============================================================
  // Datawriter
  // ============================================================

  LrvxWriterStats lrvx_data_writer_stats(LrvxDataWriterHandle writer);

  // ============================================================
  // Execution
  // ============================================================

  LrvxExecutionListenerHandle lrvx_execution_listener_create(LrvxExecutionListenerCallbacks callbacks);
  void lrvx_execution_listener_destroy(LrvxExecutionListenerHandle listener);
  LrvxExecutorHandle lrvx_executor_create(LrvxExecutorCallbacks callbacks);
  void lrvx_executor_destroy(LrvxExecutorHandle executor);
  void lrvx_executor_get_capabilities(LrvxExecutorHandle executor,
                                      LrvxExchangeCapabilities* caps_out);
  void lrvx_live_engine_set_executor(LrvxLiveEngineHandle engine, LrvxExecutorHandle executor);
  // The engine's counterpart of lrvx_runner_order_closed, over the record its
  // strategies share. The gates and the executor are the engine's, so the
  // record is kept while any one of them is attached to it.
  void lrvx_live_engine_order_closed(LrvxLiveEngineHandle engine, uint64_t order_id);
  void lrvx_runner_set_executor(LrvxRunnerHandle runner, LrvxExecutorHandle executor);
  // Tells the runner an order has reached a terminal state (filled,
  // cancelled by the venue, rejected, expired). While an executor or a
  // pre-trade gate is attached the runner keeps every order that can rest
  // and passed the gates, by id: a later Modify is judged against that order
  // and sent as it with its price and quantity changed. The host calls this
  // when it learns the order is finished and the entry is dropped; an id
  // that is not on record is ignored. A fill reported with
  // lrvx_runner_on_order_event counts on the entry and does not drop it, not
  // even the last one, so a host that never makes this call lets the record
  // grow -- one that has gates and routes orders from on_signal without an
  // executor as well. A market, IOC or FOK order is never kept and needs no
  // call, and a Cancel the strategy emits drops the entry by itself.
  // Attaching, detaching or swapping an executor empties the record; so do,
  // without an executor, attaching the first gate and detaching the last
  // one.
  //
  // The two legs of an OCO leave the record together: the venue cancels the
  // other leg when one fills or is cancelled, so a Cancel of either leg, or
  // this call with either leg's id, drops both. Without an executor only the
  // first leg is on record, under the id the emit returned: the host gives
  // the second one its id.
  //
  // A Modify that names an id not on record (never seen, not an order that
  // rests, cancelled, or reported closed here) is not put to the gates. With
  // an executor on_signal sees it and the executor is sent nothing; without
  // one, and with a gate attached, on_signal does not see it either. Both
  // times lrvx_emit_modify returns with the reason in
  // lrvx_last_error_message, ending in "[unknown_order]". Call
  // lrvx_clear_last_error first and read lrvx_last_error_code after. With
  // neither an executor nor a gate nothing is on record and on_signal sees
  // every Modify.
  void lrvx_runner_order_closed(LrvxRunnerHandle runner, uint64_t order_id);
  // Reports one order event a venue sent (a broker's order update or fill)
  // to the strategies of this runner, the way the backtest runner delivers
  // its simulator's: the runner's position tracker sees it first, then the
  // strategy's on_fill for PARTIALLY_FILLED and FILLED (and only on_fill),
  // on_order_update for every other status, with the same LrvxSymbolContext
  // and LrvxOrderEventData. So the position an on_fill reads already counts
  // the fill, and a strategy written for a backtest hears of its live orders
  // through the same callbacks.
  //
  // event->status is an lrvx::OrderEventStatus code and event->order_type an
  // lrvx::OrderType code, as in the events a strategy receives; fill_qty_raw
  // and fill_price_raw are this fill's own quantity and price, not the
  // order's running totals. A positive fill_qty_raw, whatever the status,
  // comes off what is left of the order on record (see
  // lrvx_runner_order_closed) before any strategy hears of the event, so the
  // gates judge a Modify emitted from on_fill against the rest of the order.
  //
  // The strategy that issued the order (its id is order_id >> 32) receives
  // the event, and the second leg of an OCO goes to the strategy of its
  // first leg while the pair is on record (report a leg's events before
  // lrvx_runner_order_closed). An id no attached strategy issued goes to
  // every strategy subscribed to the symbol and counts in no position. Runs
  // the callbacks on the calling thread. A status, side or order type
  // outside its range is refused: nothing is delivered and the reason is in
  // lrvx_last_error_message.
  //
  // Positions are per strategy, as in a backtest: each strategy attached to
  // a runner or a live engine reads the net position of the fills reported
  // for its own orders, not the account's and not another strategy's.
  void lrvx_runner_on_order_event(LrvxRunnerHandle runner, const LrvxOrderEventData* event);

  // The callback rate, in basis points, of a percent trailing stop
  // (lrvx_emit_trailing_stop_percent). LrvxOrder carries a trailing stop's
  // fixed offset in trailing_offset_raw and has no field for the rate, so a
  // callback that is handed an LrvxOrder asks for it here: valid only for
  // the pointer the callback received, on the thread it runs on, until it
  // returns (LrvxExecutorCallbacks.submit / replace / submit_oco and every
  // LrvxExecutionListenerCallbacks callback). A percent trailing stop has
  // trailing_offset_raw 0 and a rate above 0; every other order, a copy of
  // the struct, and any pointer outside its callback read 0. NULL reads 0
  // and records an error.
  int32_t lrvx_order_trailing_bps(const LrvxOrder* order);

  // Sets what a strategy attached to this runner holds before any fill is
  // reported: the position an account already has when a host starts or
  // restarts, which no lrvx_runner_on_order_event will ever tell of.
  // position_raw is signed (negative for a short) and avg_entry_price_raw is
  // its average entry price (0 when unknown); the strategy then reads them
  // from lrvx_position_raw and the LrvxSymbolContext of its next callback,
  // and the fills reported afterwards add to them. Positions are per
  // strategy: name the one the position belongs to. Returns 1, and 0 with
  // the reason in lrvx_last_error_message for a strategy that is not
  // attached to this runner or one that already holds a position in the
  // symbol. A position of 0 is accepted and changes nothing.
  uint8_t lrvx_runner_seed_position(LrvxRunnerHandle runner, LrvxStrategyHandle strategy,
                                    uint32_t symbol, int64_t position_raw,
                                    int64_t avg_entry_price_raw);
  // The engine's counterpart of lrvx_runner_seed_position.
  uint8_t lrvx_live_engine_seed_position(LrvxLiveEngineHandle engine,
                                         LrvxStrategyHandle strategy, uint32_t symbol,
                                         int64_t position_raw, int64_t avg_entry_price_raw);
  // The engine's counterpart of lrvx_runner_on_order_event. The event is
  // queued and returns at once; the callbacks run on the strategy's own
  // order-event consumer thread, like its trade, book and bar callbacks run
  // on the consumers of their buses, never on the calling thread.
  //
  // Ordering. A strategy hears its order events in the order they were
  // reported. An order event is handed to a strategy only after that strategy
  // has been handed every trade, book update and bar published to the engine
  // before the event was reported, so a fill never overtakes the market data
  // that preceded it. Market data published after the report may arrive on
  // either side of the event: the four streams have a consumer each and no
  // common sequence. lrvx_live_engine_drain is the barrier for a caller that
  // needs more than that.
  //
  // Before lrvx_live_engine_start and after lrvx_live_engine_stop there is no
  // consumer thread, and the callbacks run on the calling thread. An order
  // event queued before stop is delivered before stop returns.
  void lrvx_live_engine_on_order_event(LrvxLiveEngineHandle engine,
                                       const LrvxOrderEventData* event);

  // Returns once every strategy has been handed everything published to the
  // engine so far (trades, books, bars and order events) and whatever those
  // callbacks published in turn. Returns at once on an engine that is not
  // running. Stop the feed first: while it publishes faster than the callbacks
  // run, there is always something left to wait for. Never call it from a
  // strategy callback: it would wait for the callback it is in.
  void lrvx_live_engine_drain(LrvxLiveEngineHandle engine);
  void lrvx_backtest_runner_add_execution_listener(LrvxBacktestRunnerHandle runner,
                                                   LrvxExecutionListenerHandle listener);
  void lrvx_backtest_runner_set_executor(LrvxBacktestRunnerHandle runner,
                                         LrvxExecutorHandle executor);

  // ============================================================
  // Executor Fill
  // ============================================================

  uint32_t lrvx_simulated_executor_get_fills(LrvxSimulatedExecutorHandle executor,
                                             LrvxFill* fills_out, uint32_t max_fills);

  // ============================================================
  // Lrvxliveengine Disruptor
  // ============================================================

  LrvxLiveEngineHandle lrvx_live_engine_create(LrvxRegistryHandle registry);
  void lrvx_live_engine_destroy(LrvxLiveEngineHandle engine);
  // Refused, with the reason in lrvx_last_error_message, when a strategy with
  // the same subscriber id is already attached to this engine (order ids are
  // (id << 32) + n, so the two would issue the same ids) and when the id is
  // 2097151 (0x1FFFFF), the block the runner takes its own order ids from.
  // Nothing is attached then. Call lrvx_clear_last_error first and read
  // lrvx_last_error_code after.
  void lrvx_live_engine_add_strategy(LrvxLiveEngineHandle engine, LrvxStrategyHandle strategy,
                                     LrvxOnSignalCallback on_signal, void* user_data);
  void lrvx_live_engine_start(LrvxLiveEngineHandle engine);
  // Joins the consumer threads, so it waits for the callbacks in progress, then
  // calls on_stop on each strategy. on_stop is a strategy's last callback of the
  // run, unless another thread goes on reporting order events. A callback must
  // not wait for on_stop. Market data still queued may be dropped: stop the feed
  // and call lrvx_live_engine_drain first to have it delivered.
  void lrvx_live_engine_stop(LrvxLiveEngineHandle engine);
  void lrvx_live_engine_publish_trade(LrvxLiveEngineHandle engine, uint32_t symbol, double price,
                                      double qty, uint8_t is_buy, int64_t exchange_ts_ns);
  void lrvx_live_engine_publish_book_snapshot(LrvxLiveEngineHandle engine, uint32_t symbol,
                                              const double* bid_prices, const double* bid_qtys,
                                              uint32_t n_bids, const double* ask_prices,
                                              const double* ask_qtys, uint32_t n_asks,
                                              int64_t exchange_ts_ns);
  void lrvx_live_engine_publish_book_top(LrvxLiveEngineHandle engine, uint32_t symbol,
                                         uint8_t has_bid, double bid_price, double bid_qty,
                                         uint8_t has_ask, double ask_price, double ask_qty,
                                         int64_t exchange_ts_ns);
  void lrvx_live_engine_publish_bar(LrvxLiveEngineHandle engine, uint32_t symbol, uint8_t bar_type,
                                    uint64_t bar_type_param, double open, double high, double low,
                                    double close, double volume, double buy_volume,
                                    int64_t start_time_ns, int64_t end_time_ns, uint8_t close_reason);

  // ============================================================
  // Lrvxrun
  // ============================================================

  LrvxRunRecorderHandle lrvx_run_recorder_create(const char* path, const char* strategy_id,
                                                 const char* strategy_hash, int64_t run_started_ns);
  void lrvx_run_recorder_destroy(LrvxRunRecorderHandle handle);
  void lrvx_run_recorder_write_signal(LrvxRunRecorderHandle handle, int64_t run_ts_ns,
                                      int64_t feed_ts_ns, uint32_t signal_id, uint32_t flags,
                                      int64_t strength_raw, const char* name, size_t name_len,
                                      const uint32_t* symbol_ids, size_t symbol_count,
                                      const uint8_t* payload, size_t payload_len);
  // lrvx_run_recorder_write_signal with the whole 64-bit id, stored as a
  // captured signal's is: low 32 bits in signal_id, high 32 in the bytes
  // after it that used to be reserved. An id below 2^32 writes the same
  // bytes as lrvx_run_recorder_write_signal.
  void lrvx_run_recorder_write_signal64(LrvxRunRecorderHandle handle, int64_t run_ts_ns,
                                        int64_t feed_ts_ns, uint64_t signal_id, uint32_t flags,
                                        int64_t strength_raw, const char* name, size_t name_len,
                                        const uint32_t* symbol_ids, size_t symbol_count,
                                        const uint8_t* payload, size_t payload_len);
  void lrvx_run_recorder_close(LrvxRunRecorderHandle handle);
  /* Owned, but the partner is lrvx_run_reader_close rather than a
   * _destroy: the reader loads the whole trace up front, and closing it
   * frees both the file and those buffers. NULL when the path cannot be
   * read. */
  LrvxRunReaderHandle lrvx_run_reader_open(const char* path);
  void lrvx_run_reader_close(LrvxRunReaderHandle handle);
  uint64_t lrvx_run_reader_signal_count(LrvxRunReaderHandle handle);
  void lrvx_run_reader_signal_header(LrvxRunReaderHandle handle, uint64_t index,
                                     int64_t* out_run_ts, int64_t* out_feed_ts,
                                     uint32_t* out_signal_id, uint32_t* out_flags,
                                     int64_t* out_strength_raw, uint64_t* out_name_len,
                                     uint64_t* out_symbol_count, uint64_t* out_payload_len);
  // The whole 64-bit id of signal `index`. lrvx_run_reader_signal_header
  // reports its low 32 bits, as it always has; the two differ for a signal a
  // runner captured, whose id is its order id ((subscriber id << 32) + n).
  // 0 when index is out of range.
  uint64_t lrvx_run_reader_signal_id64(LrvxRunReaderHandle handle, uint64_t index);
  uint64_t lrvx_run_reader_signal_payload(LrvxRunReaderHandle handle, uint64_t index, uint8_t* out,
                                          uint64_t max_bytes);

  // ============================================================
  // Funding Schedule
  // ============================================================

  LrvxFundingScheduleHandle lrvx_funding_schedule_create(void);
  void lrvx_funding_schedule_destroy(LrvxFundingScheduleHandle h);
  // 0 when the file cannot be opened: the schedule keeps the tape it had and
  // lrvx_last_error_message names the path.
  uint8_t lrvx_funding_schedule_load_tape(LrvxFundingScheduleHandle h, const char* path);

  // ============================================================
  // Logger
  // ============================================================

  // Routes every log line to `callback` (NULL restores the default console
  // logger). Any thread may log while it is replaced or removed: once this
  // returns, the previous callback is no longer running on another thread
  // and is not called again, so its user_data may be freed. A callback may
  // replace or remove itself, also from a line it logs inside itself. The
  // wait is for the other threads' calls into the previous callback, so do
  // not call this while holding a lock that callback takes.
  void lrvx_set_log_callback(LrvxLogCallback callback, void* user_data);

  // ============================================================
  // Merged Tape Reader
  // ============================================================

  LrvxMergedTapeReaderHandle lrvx_merged_tape_reader_create(const char* const* paths,
                                                            uint32_t n_paths, int64_t from_ns,
                                                            int64_t to_ns,
                                                            const uint32_t* symbol_filter,
                                                            uint32_t n_filter);

  // ============================================================
  // Metrics
  // ============================================================

  LrvxPnLTrackerHandle lrvx_pnl_tracker_create(LrvxPnLTrackerCallbacks callbacks);
  void lrvx_pnl_tracker_destroy(LrvxPnLTrackerHandle tracker);
  void lrvx_live_engine_set_pnl_tracker(LrvxLiveEngineHandle engine, LrvxPnLTrackerHandle tracker);
  void lrvx_runner_set_pnl_tracker(LrvxRunnerHandle runner, LrvxPnLTrackerHandle tracker);

  // ============================================================
  // Multi Tf Helpers
  // ============================================================

  uint8_t lrvx_strategy_last_closed_bar(LrvxStrategyHandle s, uint32_t symbol, uint8_t bar_type,
                                        uint64_t param, LrvxBar* out);
  uint32_t lrvx_strategy_last_n_closed_bars(LrvxStrategyHandle s, uint32_t symbol, uint8_t bar_type,
                                            uint64_t param, LrvxBar* bars_out, uint32_t max_bars);
  uint32_t lrvx_strategy_get_bar_ring_capacity(LrvxStrategyHandle s);
  void lrvx_strategy_set_bar_ring_capacity(LrvxStrategyHandle s, uint32_t capacity);

  // ============================================================
  // Order Book
  // ============================================================

  uint32_t lrvx_book_get_bids(LrvxBookHandle book, double* prices_out, double* qtys_out,
                              uint32_t max_levels);

  // ============================================================
  // Partitioner
  // ============================================================

  LrvxPartitionerHandle lrvx_partitioner_create(const char* data_dir);

  // ============================================================
  // Recorder
  // ============================================================

  LrvxMarketDataRecorderHandle lrvx_market_data_recorder_create(LrvxMarketDataRecorderCallbacks callbacks);
  void lrvx_market_data_recorder_destroy(LrvxMarketDataRecorderHandle recorder);
  void lrvx_live_engine_set_market_data_recorder(LrvxLiveEngineHandle engine,
                                                 LrvxMarketDataRecorderHandle recorder);
  void lrvx_runner_set_market_data_recorder(LrvxRunnerHandle runner,
                                            LrvxMarketDataRecorderHandle recorder);

  // ============================================================
  // Replay
  // ============================================================

  LrvxReplaySourceHandle lrvx_replay_source_create(LrvxReplaySourceCallbacks callbacks);
  void lrvx_replay_source_destroy(LrvxReplaySourceHandle source);
  uint8_t lrvx_replay_source_seek_to(LrvxReplaySourceHandle source, int64_t timestamp_ns);

  // ============================================================
  // Risk
  // ============================================================

  // The gates of each runner, in one place.
  //
  //   What is never asked, on any runner. A Cancel and a CancelAll pass
  //   unasked: they add no exposure, and a triggered kill switch must not
  //   hold back a cancel. A reduce-only order passes unasked as well, so
  //   that a tightened limit cannot hold a strategy in a position, and so
  //   does a Modify of one. The three runners share the one rule
  //   (passesPreTradeGatesUnasked and modifyPassesPreTradeGatesUnasked in
  //   lrvx/strategy/signal.h).
  //
  //   Modify. It can make a resting order larger or move it through the
  //   market, so it passes unasked only when it surely adds no risk: the
  //   price the order works at stays, and the new quantity is not above what
  //   is left of the order (its quantity minus the fills the runner knows
  //   of). Any other Modify is put to the gates as the order it would
  //   become, in the form of a new order: order_id, symbol, side and
  //   order_type of the order (a limit is LRVX_SIGNAL_TYPE_LIMIT, not
  //   LRVX_SIGNAL_TYPE_MODIFY), the new quantity, and the new price where
  //   the order works -- trigger_price of a stop-market, take-profit-market
  //   or trailing order, price of every other. new_price and new_quantity
  //   are 0. A gate tells it from a new order by the order_id, which it has
  //   been shown before; one that adds up what it let through keeps that by
  //   order_id and replaces the entry instead of adding to it. A refused
  //   Modify leaves the order working as it was. A Modify of an id the
  //   runner does not know gives the gates nothing to judge, so they are not
  //   asked: see lrvx_runner_order_closed for a runner and a live engine; in
  //   a backtest the executor answers it.
  //
  //   Runner and live engine. Every other signal -- an order that is not
  //   reduce-only, an OCO (as one signal with both prices), either liquidity
  //   signal, a Modify as above -- is put to the kill switch, the order
  //   validator and the risk manager, in that order. The
  //   first that returns 0 drops it: on_signal, the executor and the PnL /
  //   storage observers do not see it. A signal that passes, asked or not,
  //   goes to on_signal, then to the executor, then to the observers.
  //   on_signal is an observer too: with a NULL on_signal the gates are
  //   asked and the executor is called exactly the same. To judge a Modify
  //   the runner keeps the orders it let through, also with no executor
  //   attached: a host that routes orders from on_signal reports the fills
  //   (lrvx_runner_on_order_event) and the orders that ended
  //   (lrvx_runner_order_closed), or what is left reads too high and the
  //   record grows.
  //
  //   Backtest runner. Every other signal that creates an order is put to
  //   the gates: Market, Limit, the Stop and TakeProfit pairs, TrailingStop,
  //   and each of the two legs of an OCO, a limit order each (either leg
  //   refused drops the pair), and a Modify as above. The order is the same:
  //   kill switch, order validator, risk manager. A kill switch that
  //   returned 0 stays triggered for the rest of the run. What is left of an
  //   order is the simulator's count; an executor attached with
  //   lrvx_backtest_runner_set_executor reports no fill to the runner, so
  //   there it is the whole quantity the order was last given.
  //
  // What the emitter learns of a drop. The emit that produced the signal has
  // already returned an order id, so a drop by any of the three gates leaves
  // its reason in the last error of the emitting thread, the way a refused
  // Modify does: lrvx_last_error_message reads
  //   "emit: <type> signal for order <id> on symbol <n> was dropped by the
  //    <gate>; <outcome> [<token>]"
  // with <gate> / <token> one of kill switch / kill_switch, order validator /
  // order_validator, risk manager / risk_manager, and <outcome> "it reached
  // neither on_signal nor the executor" on a runner or live engine and "it
  // reached no executor" on a backtest runner. Call lrvx_clear_last_error
  // before the lrvx_emit_* call and read lrvx_last_error_code after it; the
  // Python emit methods clear it themselves, so a strategy reads
  // last_error() right after the emit, inside the callback that emitted.
  LrvxRiskManagerHandle lrvx_risk_manager_create(LrvxRiskManagerCallbacks callbacks);
  void lrvx_risk_manager_destroy(LrvxRiskManagerHandle rm);
  LrvxKillSwitchHandle lrvx_kill_switch_create(LrvxKillSwitchCallbacks callbacks);
  void lrvx_kill_switch_destroy(LrvxKillSwitchHandle ks);
  LrvxOrderValidatorHandle lrvx_order_validator_create(LrvxOrderValidatorCallbacks callbacks);
  void lrvx_order_validator_destroy(LrvxOrderValidatorHandle ov);
  void lrvx_live_engine_set_risk_manager(LrvxLiveEngineHandle engine, LrvxRiskManagerHandle rm);
  void lrvx_live_engine_set_kill_switch(LrvxLiveEngineHandle engine, LrvxKillSwitchHandle ks);
  void lrvx_live_engine_set_order_validator(LrvxLiveEngineHandle engine, LrvxOrderValidatorHandle ov);
  void lrvx_runner_set_risk_manager(LrvxRunnerHandle runner, LrvxRiskManagerHandle rm);
  void lrvx_runner_set_kill_switch(LrvxRunnerHandle runner, LrvxKillSwitchHandle ks);
  void lrvx_runner_set_order_validator(LrvxRunnerHandle runner, LrvxOrderValidatorHandle ov);

  // ============================================================
  // Segment
  // ============================================================

  // validate returns 0 for a segment that fails its checks and for a file it
  // could not read; only the unreadable file leaves a reason in
  // lrvx_last_error_message. merge returns 1 only when every input was merged
  // and at least one event was written, the rule every merge call follows
  // (LrvxMergeResult.success, lrvx_segment_merge_dir_report). It returns 0
  // when no segment was merged, with the reason in the last error, and 0 when
  // some segments could not be opened or are damaged: what could be read is
  // still written to the output, and the last error names each of them
  // ("lrvx_segment_merge: merged N segment(s); errors: Cannot open: <path>;
  // ..."). output_path with the extension of a segment (.lrvx, .floxlog) is
  // the file to write; any other, and one that is a directory, is the
  // directory to write to.
  uint8_t lrvx_segment_validate(const char* path);
  uint8_t lrvx_segment_merge(const char* input_dir, const char* output_path);
  // merge, split, export, recompress and the extracts write to a temporary
  // file beside the output and rename it over the output when it is complete.
  // The output may be an input (a CSV or JSON export refuses that), and after
  // a failure a file that was at the output is as it was. A damaged input is a
  // failure; a merge still writes what it could read of its inputs, but only
  // when no file is at the output, and segments_merged counts the inputs that
  // were read whole. The reason for success = 0 is in lrvx_last_error_message.
  /* input_paths is one buffer holding num_paths consecutive NUL-terminated
   * paths, back to back ("a.lrvx\0b.lrvx\0"). The function walks forward
   * exactly num_paths times and has no way to notice a buffer that ends
   * early -- pass the count the buffer actually contains. NULL input_paths
   * or output_dir returns success = 0.
   *
   * lrvx_backtest_runner_run_tapes takes the ordinary const char* const*
   * array instead; prefer that shape in new code. */
  LrvxMergeResult lrvx_segment_merge_full(const char* input_paths, size_t num_paths,
                                          const char* output_dir, const char* output_name,
                                          uint8_t sort);
  LrvxMergeResult lrvx_segment_merge_dir(const char* input_dir, const char* output_dir);
  // The same merge, also saying where the merged segment was written and
  // everything that went wrong. Returns the result's success flag; the
  // counts go to *result_out, the path of the segment written to
  // output_path_out and the errors to errors_out, one per line ("\n"
  // between them, none after the last). A segment that could not be opened is
  // an error line ("Cannot open: <path>") while the others are still merged;
  // a damaged one is a line too, and gives the events that could be read.
  // Both strings are truncated to their buffer and always terminated; any of
  // the three outputs may be NULL. On failure the errors are also in
  // lrvx_last_error_message, joined with "; ".
  uint8_t lrvx_segment_merge_dir_report(const char* input_dir, const char* output_dir,
                                        LrvxMergeResult* result_out, char* output_path_out,
                                        size_t output_path_len, char* errors_out,
                                        size_t errors_len);
  // Mode 0 splits by time_interval_ns, 1 and 2 by per_file, the events or the
  // bytes of a part, and 3 by symbol. 0 in either is the default: an hour,
  // a million events, 256 MB.
  LrvxSplitResult lrvx_segment_split(const char* input_path, const char* output_dir, uint8_t mode,
                                     int64_t time_interval_ns, uint64_t per_file);
  LrvxExportResult lrvx_segment_export(const char* input_path, const char* output_path,
                                       uint8_t format, int64_t from_ns, int64_t to_ns,
                                       const uint32_t* symbols, uint32_t num_symbols);
  // recompress returns 0, and the two extracts return 0 events, when the
  // input cannot be read whole or the output cannot be written, with the
  // reason in lrvx_last_error_message. An extract that matches nothing also returns 0
  // and records no error: call lrvx_clear_last_error first and read
  // lrvx_last_error_code after to tell the two apart.
  uint8_t lrvx_segment_recompress(const char* input_path, const char* output_path,
                                  uint8_t compression);
  uint64_t lrvx_segment_extract_symbols(const char* input_path, const char* output_path,
                                        const uint32_t* symbols, uint32_t num_symbols);
  uint64_t lrvx_segment_extract_time_range(const char* input_path, const char* output_path,
                                           int64_t from_ns, int64_t to_ns);

  // ============================================================
  // Signal Emission
  // ============================================================

  uint64_t lrvx_emit_market_buy(LrvxStrategyHandle s, uint32_t symbol, int64_t qty_raw);
  uint64_t lrvx_emit_market_sell(LrvxStrategyHandle s, uint32_t symbol, int64_t qty_raw);
  uint64_t lrvx_emit_limit_buy(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                               int64_t qty_raw);
  uint64_t lrvx_emit_limit_sell(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                                int64_t qty_raw);
  void lrvx_emit_cancel(LrvxStrategyHandle s, uint64_t order_id);
  void lrvx_emit_cancel_all(LrvxStrategyHandle s, uint32_t symbol);
  void lrvx_emit_modify(LrvxStrategyHandle s, uint64_t order_id, int64_t new_price_raw,
                        int64_t new_qty_raw);
  uint64_t lrvx_emit_stop_market(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                 int64_t trigger_raw, int64_t qty_raw);
  uint64_t lrvx_emit_stop_limit(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                int64_t trigger_raw, int64_t limit_raw, int64_t qty_raw);
  uint64_t lrvx_emit_take_profit_market(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                        int64_t trigger_raw, int64_t qty_raw);
  uint64_t lrvx_emit_trailing_stop(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                   int64_t offset_raw, int64_t qty_raw);
  uint64_t lrvx_emit_trailing_stop_percent(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                           int32_t callback_bps, int64_t qty_raw);
  uint64_t lrvx_emit_take_profit_limit(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                       int64_t trigger_raw, int64_t limit_raw, int64_t qty_raw);
  uint64_t lrvx_emit_limit_buy_tif(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                                   int64_t qty_raw, uint8_t time_in_force);
  uint64_t lrvx_emit_limit_sell_tif(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                                    int64_t qty_raw, uint8_t time_in_force);
  uint64_t lrvx_emit_close_position(LrvxStrategyHandle s, uint32_t symbol);

  // ============================================================
  // Simulated Executor
  // ============================================================

  LrvxSimulatedExecutorHandle lrvx_simulated_executor_create(void);
  void lrvx_simulated_executor_destroy(LrvxSimulatedExecutorHandle executor);
  void lrvx_simulated_executor_submit_order(LrvxSimulatedExecutorHandle executor, uint64_t id,
                                            uint8_t side, double price, double quantity,
                                            uint8_t order_type, uint32_t symbol);
  void lrvx_simulated_executor_submit_bracket(LrvxSimulatedExecutorHandle executor,
                                              uint64_t bracket_id, uint32_t symbol,
                                              uint8_t entry_side, uint8_t entry_type,
                                              double entry_price, double quantity, uint8_t tp_side,
                                              uint8_t tp_type, double tp_price, uint8_t stop_side,
                                              uint8_t stop_type, double stop_trigger_price);
  uint8_t lrvx_simulated_executor_bracket_state(LrvxSimulatedExecutorHandle executor,
                                                uint64_t bracket_id);
  void lrvx_simulated_executor_on_bar(LrvxSimulatedExecutorHandle executor, uint32_t symbol,
                                      double close_price);
  void lrvx_simulated_executor_advance_clock(LrvxSimulatedExecutorHandle executor,
                                             int64_t timestamp_ns);
  uint32_t lrvx_simulated_executor_fill_count(LrvxSimulatedExecutorHandle executor);

  // ============================================================
  // Storage
  // ============================================================

  LrvxStorageSinkHandle lrvx_storage_sink_create(LrvxStorageSinkCallbacks callbacks);
  void lrvx_storage_sink_destroy(LrvxStorageSinkHandle sink);
  void lrvx_live_engine_set_storage_sink(LrvxLiveEngineHandle engine, LrvxStorageSinkHandle sink);
  void lrvx_runner_set_storage_sink(LrvxRunnerHandle runner, LrvxStorageSinkHandle sink);

  // ============================================================
  // Strategy Lifecycle
  // ============================================================

  // NULL, with the reason in lrvx_last_error_message, when the strategy
  // cannot be built: a symbol id the registry does not hold, a NULL symbols
  // array with num_symbols > 0, or the reserved subscriber id 4294967295
  // (0xFFFFFFFF), the block the position tracker numbers its explicit fills
  // from.
  LrvxStrategyHandle lrvx_strategy_create(uint32_t id, const uint32_t* symbols,
                                          uint32_t num_symbols, LrvxRegistryHandle registry,
                                          LrvxStrategyCallbacks callbacks);
  void lrvx_strategy_destroy(LrvxStrategyHandle strategy);
  LrvxStrategyHandle lrvx_strategy_create_p(uint32_t id, const uint32_t* symbols,
                                            uint32_t num_symbols, LrvxRegistryHandle registry,
                                            const LrvxStrategyCallbacks* callbacks);
  // The subscriber id a strategy holds, and a way to change it before the
  // strategy is attached and before it emits: its order ids are
  // (id << 32) + n.
  uint32_t lrvx_strategy_id(LrvxStrategyHandle strategy);
  void lrvx_strategy_set_id(LrvxStrategyHandle strategy, uint32_t id);

  // ============================================================
  // Strategyrunner Synchronous
  // ============================================================

  LrvxRunnerHandle lrvx_runner_create(LrvxRegistryHandle registry, LrvxOnSignalCallback on_signal,
                                      void* user_data);
  void lrvx_runner_destroy(LrvxRunnerHandle runner);
  // Refused, with the reason in lrvx_last_error_message, when a strategy with
  // the same subscriber id is already attached here (order ids are
  // (id << 32) + n, so the two would issue the same ids) and when the id is
  // 2097151 (0x1FFFFF), the block the runner takes its own order ids from.
  // Nothing is attached then. Call lrvx_clear_last_error first and read
  // lrvx_last_error_code after.
  void lrvx_runner_add_strategy(LrvxRunnerHandle runner, LrvxStrategyHandle strategy);
  void lrvx_runner_start(LrvxRunnerHandle runner);
  void lrvx_runner_stop(LrvxRunnerHandle runner);
  void lrvx_runner_on_trade(LrvxRunnerHandle runner, uint32_t symbol, double price, double qty,
                            uint8_t is_buy, int64_t exchange_ts_ns);
  void lrvx_runner_on_book_snapshot(LrvxRunnerHandle runner, uint32_t symbol,
                                    const double* bid_prices, const double* bid_qtys,
                                    uint32_t n_bids, const double* ask_prices,
                                    const double* ask_qtys, uint32_t n_asks, int64_t exchange_ts_ns);
  void lrvx_runner_on_book_top(LrvxRunnerHandle runner, uint32_t symbol, uint8_t has_bid,
                               double bid_price, double bid_qty, uint8_t has_ask,
                               double ask_price, double ask_qty, int64_t exchange_ts_ns);
  void lrvx_runner_on_bar(LrvxRunnerHandle runner, uint32_t symbol, uint8_t bar_type,
                          uint64_t bar_type_param, double open, double high, double low,
                          double close, double volume, double buy_volume, int64_t start_time_ns,
                          int64_t end_time_ns, uint8_t close_reason);

  // ============================================================
  // Symbol Registry
  // ============================================================

  LrvxRegistryHandle lrvx_registry_create(void);
  void lrvx_registry_destroy(LrvxRegistryHandle registry);
  uint32_t lrvx_registry_add_symbol(LrvxRegistryHandle registry, const char* exchange,
                                    const char* name, double tick_size);
  // The same, with the venue's order-quantity step. A positive lot_size is
  // declared: a simulated venue refuses an order whose quantity is not a
  // whole number of it (reject reason "quantity_off_lot"), as it refuses a
  // price off the tick. Zero or less declares none and quantities are not
  // checked, which is what lrvx_registry_add_symbol does.
  uint32_t lrvx_registry_add_symbol_with_lot(LrvxRegistryHandle registry, const char* exchange,
                                             const char* name, double tick_size,
                                             double lot_size);
  uint8_t lrvx_registry_get_symbol_id(LrvxRegistryHandle registry, const char* exchange,
                                      const char* name, uint32_t* id_out);
  uint8_t lrvx_registry_get_symbol_name(LrvxRegistryHandle registry, uint32_t symbol_id,
                                        char* exchange_out, size_t exchange_len, char* name_out,
                                        size_t name_len);
  // The price tick an entry holds now, and whether it is declared. Returns 1
  // and fills the outputs when symbol_id is registered, 0 otherwise. An entry
  // registered without a tick holds 0.01 for its book with *declared_out 0:
  // order prices are not checked against it. A tick given at registration,
  // or one a connector read from the venue and applied since, reads back with
  // *declared_out 1. declared_out may be NULL.
  uint8_t lrvx_registry_get_symbol_tick(LrvxRegistryHandle registry, uint32_t symbol_id,
                                        double* tick_size_out, uint8_t* declared_out);
  // The same for the order-quantity step. An entry that declares no lot reads
  // 0.0 with *declared_out 0: order quantities are not checked.
  uint8_t lrvx_registry_get_symbol_lot(LrvxRegistryHandle registry, uint32_t symbol_id,
                                       double* lot_size_out, uint8_t* declared_out);
  uint32_t lrvx_registry_symbol_count(LrvxRegistryHandle registry);

  // ============================================================
  // Tape Diff
  // ============================================================

  LrvxTapeDiffHandle lrvx_tape_diff_create(const char* left_path, const char* right_path,
                                           uint32_t max_mismatches, int64_t field_tolerance_ns);

  // ============================================================
  // History
  //
  // A fixed-capacity ring of the last values of a series, indexed newest
  // first: index 0 is the value pushed last, 1 the one before. Once full, a
  // push drops the oldest. A NaN is stored as given. Same class as
  // lrvx::History (include/lrvx/strategy/history.h).
  //
  // lrvx_crossed_above(a_prev, a, b_prev, b) is 1 when a was at or below b on
  // the previous step and is strictly above it now; lrvx_crossed_below the
  // mirror. Compare against a level by passing it as both b_prev and b. A
  // NaN anywhere is no cross.
  // ============================================================

  // NULL with code 2 for a capacity of 0.
  LrvxHistoryHandle lrvx_history_create(uint32_t capacity);
  void lrvx_history_destroy(LrvxHistoryHandle h);
  void lrvx_history_push(LrvxHistoryHandle h, double value);
  // 0 with code 2 for an index at or past size.
  double lrvx_history_get(LrvxHistoryHandle h, uint32_t index);
  uint32_t lrvx_history_size(LrvxHistoryHandle h);
  uint32_t lrvx_history_capacity(LrvxHistoryHandle h);
  uint8_t lrvx_history_full(LrvxHistoryHandle h);
  uint8_t lrvx_crossed_above(double a_prev, double a, double b_prev, double b);
  uint8_t lrvx_crossed_below(double a_prev, double a, double b_prev, double b);

  // ============================================================
  // Trace Attach
  // ============================================================

  void lrvx_runner_attach_trace_recorder(LrvxRunnerHandle runner, LrvxRunRecorderHandle recorder);
  void lrvx_runner_set_trace_feed_ts_ns(LrvxRunnerHandle runner, int64_t feed_ts_ns);
  void lrvx_runner_trace_order_event(LrvxRunnerHandle runner, uint64_t order_id,
                                     uint64_t parent_signal_id, uint32_t symbol_id,
                                     uint8_t event_kind, uint8_t side, uint8_t order_type,
                                     int64_t price_raw, int64_t qty_raw, uint32_t flags);
  void lrvx_runner_trace_fill(LrvxRunnerHandle runner, uint64_t order_id, uint64_t fill_id,
                              int64_t price_raw, int64_t qty_raw, int64_t fee_raw,
                              uint32_t symbol_id, uint8_t side, uint8_t liquidity);

  // ============================================================
  // Validation
  // ============================================================

  LrvxSegmentValidation lrvx_segment_validate_full(const char* path, uint8_t verify_crc,
                                                   uint8_t verify_timestamps);
  // A directory that does not exist or cannot be listed validates as not
  // valid with every count zero, and the reason, naming the directory, is in
  // lrvx_last_error_message. A directory whose segments fail their checks is
  // not valid either and records no error: call lrvx_clear_last_error first
  // and read lrvx_last_error_code after to tell the two apart.
  LrvxDatasetValidation lrvx_dataset_validate(const char* data_dir);

  // ============================================================
  // Walk Forward
  // ============================================================

  // Returns the fold count. Zero is a result (a file too short for one fold)
  // and also the failure value: a CSV that cannot be opened, a row that
  // cannot be parsed and a symbol name the registry does not hold each return
  // 0 with the reason in lrvx_last_error_message. Call lrvx_clear_last_error
  // first and read lrvx_last_error_code after to tell the two apart.
  uint32_t lrvx_walk_forward_run_csv(LrvxRegistryHandle registry, const char* csv_path,
                                     const char* symbol, double fee_rate, double initial_capital,
                                     const LrvxWalkForwardConfig* cfg,
                                     LrvxWalkForwardFactoryFn factory, void* user_data,
                                     LrvxWalkForwardFold* folds_out, uint32_t max_folds);

  // ============================================================
  // Diagnostics
  // ============================================================

  /* ABI version compiled into the library. Compare against the
   * LRVX_CAPI_ABI_VERSION macro from the header you built with and refuse
   * the mismatch: the structs on this boundary have no reserved tail, so
   * a skew shows up as wrong numbers rather than a failed load. */
  uint32_t lrvx_capi_abi_version(void);

  /* The release the library was built from, e.g. "1.2.3": the
   * `project(lrvx VERSION ...)` of the tree, the same string as Python's
   * lrvx.__version__. Separate from lrvx_capi_abi_version(), which moves
   * only when this boundary changes shape. Static storage; the same
   * pointer on every call. */
  const char* lrvx_version(void);

  /* The last failure on the calling thread, set by a call that returned
   * its failure value. 0 = no error recorded, 1 = a NULL handle was
   * passed, 2 = an exception was stopped at the boundary. The value is
   * only meaningful straight after a call that reported failure; it is
   * not cleared by a successful call. */
  int lrvx_last_error_code(void);

  /* Text for the code above: the function that failed, and what the
   * exception said. The functions that open a path -- the run_* calls,
   * lrvx_walk_forward_run_csv and _run_csv_result, lrvx_run_reader_open,
   * lrvx_run_recorder_create, lrvx_tape_diff_create,
   * lrvx_merged_tape_reader_create, lrvx_funding_schedule_load_tape, and a
   * segment merge, split or export that ends with success = 0 (every error
   * it collected, joined with "; "), a segment
   * recompress or extract that could not read or write, and a strategy a
   * runner or engine refuses to attach -- leave the reason here beside their
   * failure value. Never NULL -- an empty string
   * means nothing has been recorded on this thread. Valid until the next
   * failure on this thread or the next lrvx_clear_last_error. */
  const char* lrvx_last_error_message(void);

  void lrvx_clear_last_error(void);

#ifdef __cplusplus
}
#endif
