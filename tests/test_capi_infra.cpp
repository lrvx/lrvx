#include "lrvx/capi/lrvx_capi.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include "support/streaming_indicator_cases.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

// ============================================================
// Order book
// ============================================================

TEST(CapiBookTest, CreateAndQuery)
{
  LrvxBookHandle book = lrvx_book_create(0.01);
  ASSERT_NE(book, nullptr);

  double p = 0;
  EXPECT_EQ(lrvx_book_best_bid(book, &p), 0);
  EXPECT_EQ(lrvx_book_best_ask(book, &p), 0);

  double bids_p[] = {100.0, 99.99};
  double bids_q[] = {1.5, 2.0};
  double asks_p[] = {100.01, 100.02};
  double asks_q[] = {0.5, 1.0};
  lrvx_book_apply_snapshot(book, bids_p, bids_q, 2, asks_p, asks_q, 2);

  EXPECT_EQ(lrvx_book_best_bid(book, &p), 1);
  EXPECT_NEAR(p, 100.0, 0.001);

  EXPECT_EQ(lrvx_book_best_ask(book, &p), 1);
  EXPECT_NEAR(p, 100.01, 0.001);

  double mid = 0;
  EXPECT_EQ(lrvx_book_mid(book, &mid), 1);
  EXPECT_NEAR(mid, 100.005, 0.001);

  double spread = 0;
  EXPECT_EQ(lrvx_book_spread(book, &spread), 1);
  EXPECT_NEAR(spread, 0.01, 0.001);

  EXPECT_EQ(lrvx_book_is_crossed(book), 0);

  double prices[10], qtys[10];
  uint32_t n = lrvx_book_get_bids(book, prices, qtys, 10);
  EXPECT_GE(n, 1u);
  EXPECT_NEAR(prices[0], 100.0, 0.001);

  lrvx_book_clear(book);
  EXPECT_EQ(lrvx_book_best_bid(book, &p), 0);

  lrvx_book_destroy(book);
}

// ============================================================
// Executor
// ============================================================

TEST(CapiExecutorTest, SubmitAndFill)
{
  LrvxSimulatedExecutorHandle exec = lrvx_simulated_executor_create();
  ASSERT_NE(exec, nullptr);

  lrvx_simulated_executor_submit_order(exec, 1, 0, 100.0, 1.0, 0, 1);
  lrvx_simulated_executor_on_bar(exec, 1, 100.0);

  EXPECT_GE(lrvx_simulated_executor_fill_count(exec), 0u);

  lrvx_simulated_executor_destroy(exec);
}

// ============================================================
// Position tracker
// ============================================================

TEST(CapiPositionTest, TrackFills)
{
  LrvxPositionTrackerHandle tracker = lrvx_position_tracker_create(0);
  ASSERT_NE(tracker, nullptr);

  lrvx_position_tracker_on_fill(tracker, 1, 0, 100.0, 1.0);
  EXPECT_NEAR(lrvx_position_tracker_position(tracker, 1), 1.0, 0.001);
  EXPECT_NEAR(lrvx_position_tracker_avg_entry(tracker, 1), 100.0, 0.01);

  lrvx_position_tracker_on_fill(tracker, 1, 1, 110.0, 1.0);
  EXPECT_NEAR(lrvx_position_tracker_position(tracker, 1), 0.0, 0.001);
  EXPECT_GT(lrvx_position_tracker_realized_pnl(tracker, 1), 0.0);

  lrvx_position_tracker_destroy(tracker);
}

// ============================================================
// Volume profile
// ============================================================

TEST(CapiProfileTest, VolumeProfile)
{
  LrvxVolumeProfileHandle vp = lrvx_volume_profile_create(0.01);
  ASSERT_NE(vp, nullptr);

  lrvx_volume_profile_add_trade(vp, 100.0, 10.0, 1);
  lrvx_volume_profile_add_trade(vp, 100.0, 5.0, 0);
  lrvx_volume_profile_add_trade(vp, 101.0, 3.0, 1);

  EXPECT_GT(lrvx_volume_profile_total_volume(vp), 0.0);
  EXPECT_GT(lrvx_volume_profile_num_levels(vp), 0u);

  lrvx_volume_profile_clear(vp);
  EXPECT_EQ(lrvx_volume_profile_num_levels(vp), 0u);

  lrvx_volume_profile_destroy(vp);
}

// ============================================================
// Stats
// ============================================================

TEST(CapiStatsTest, Correlation)
{
  double x[] = {1, 2, 3, 4, 5};
  double y[] = {1, 2, 3, 4, 5};
  EXPECT_NEAR(lrvx_stat_correlation(x, y, 5), 1.0, 0.001);

  double z[] = {5, 4, 3, 2, 1};
  EXPECT_NEAR(lrvx_stat_correlation(x, z, 5), -1.0, 0.001);
}

TEST(CapiStatsTest, ProfitFactorAndWinRate)
{
  double pnl[] = {100, -50, 200, -30};
  EXPECT_GT(lrvx_stat_profit_factor(pnl, 4), 1.0);
  EXPECT_NEAR(lrvx_stat_win_rate(pnl, 4), 0.5, 0.001);
}

TEST(CapiStatsTest, BootstrapCI)
{
  double data[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  double lo, med, hi;
  lrvx_stat_bootstrap_ci(data, 10, 0.95, 1000, &lo, &med, &hi);
  EXPECT_LT(lo, med);
  EXPECT_LT(med, hi);
  EXPECT_NEAR(med, 5.5, 1.0);
}

// #888: a NaN in the data gives NaN, no data or no resamples gives NaN instead
// of a crash, and the p-value is (count + 1) / (n + 1) as in the C++ API.
TEST(CapiStatsTest, NaNAndEmptyInputsGiveNaN)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  double clean[] = {0.1, -0.2, 0.3, 0.05, -0.1};
  double withNaN[] = {0.1, -0.2, nan, 0.05, -0.1};

  EXPECT_TRUE(std::isnan(lrvx_stat_permutation_test(withNaN, 5, clean, 5, 1000)));
  EXPECT_TRUE(std::isnan(lrvx_stat_permutation_test(clean, 5, withNaN, 5, 1000)));
  EXPECT_TRUE(std::isnan(lrvx_stat_permutation_test(clean, 0, clean, 5, 1000)));
  EXPECT_TRUE(std::isnan(lrvx_stat_permutation_test(clean, 5, clean, 5, 0)));

  double lo = 0, med = 0, hi = 0;
  lrvx_stat_bootstrap_ci(withNaN, 5, 0.95, 1000, &lo, &med, &hi);
  EXPECT_TRUE(std::isnan(lo) && std::isnan(med) && std::isnan(hi));
  lo = med = hi = 0;
  lrvx_stat_bootstrap_ci(clean, 5, 0.95, 0, &lo, &med, &hi);
  EXPECT_TRUE(std::isnan(lo) && std::isnan(med) && std::isnan(hi));
  lo = med = hi = 0;
  lrvx_stat_bootstrap_ci(clean, 0, 0.95, 1000, &lo, &med, &hi);
  EXPECT_TRUE(std::isnan(lo) && std::isnan(med) && std::isnan(hi));

  double pnl[] = {1, nan, 2, -2, 3};
  EXPECT_TRUE(std::isnan(lrvx_stat_profit_factor(pnl, 5)));
  EXPECT_TRUE(std::isnan(lrvx_stat_win_rate(pnl, 5)));
}

TEST(CapiStatsTest, InfinityAndNaNLevelGiveNaN)
{
  const double inf = std::numeric_limits<double>::infinity();
  double clean[] = {0.1, -0.2, 0.3, 0.05, -0.1};
  double withInf[] = {0.1, -0.2, inf, 0.05, -inf};

  EXPECT_TRUE(std::isnan(lrvx_stat_permutation_test(withInf, 5, clean, 5, 1000)));
  EXPECT_TRUE(std::isnan(lrvx_stat_permutation_test(clean, 5, withInf, 5, 1000)));

  double lo = 0, med = 0, hi = 0;
  lrvx_stat_bootstrap_ci(withInf, 5, 0.95, 1000, &lo, &med, &hi);
  EXPECT_TRUE(std::isnan(lo) && std::isnan(med) && std::isnan(hi));
  lo = med = hi = 0;
  lrvx_stat_bootstrap_ci(clean, 5, std::numeric_limits<double>::quiet_NaN(), 1000, &lo, &med,
                         &hi);
  EXPECT_TRUE(std::isnan(lo) && std::isnan(med) && std::isnan(hi));
}

TEST(CapiStatsTest, PermutationTestFarApartGroups)
{
  double g1[50];
  double g2[50];
  for (int i = 0; i < 50; ++i)
  {
    g1[i] = 0.01 * i;
    g2[i] = 100.0 + 0.01 * i;
  }
  EXPECT_DOUBLE_EQ(lrvx_stat_permutation_test(g1, 50, g2, 50, 1000), 1.0 / 1001.0);
}

TEST(CapiStatsTest, PermutationTest)
{
  // Very different groups — should be significant
  double g1[] = {1, 2, 3, 4, 5};
  double g2[] = {100, 200, 300, 400, 500};
  double pval = lrvx_stat_permutation_test(g1, 5, g2, 5, 5000);
  EXPECT_LT(pval, 0.05);

  // Same distribution — should NOT be significant
  double g3[] = {1, 2, 3, 4, 5};
  double g4[] = {1, 2, 3, 4, 5};
  double pval2 = lrvx_stat_permutation_test(g3, 5, g4, 5, 5000);
  EXPECT_GT(pval2, 0.5);
}

// ============================================================
// L3 Book
// ============================================================

TEST(CapiL3BookTest, AddRemoveQuery)
{
  LrvxL3BookHandle book = lrvx_l3_book_create();
  ASSERT_NE(book, nullptr);

  lrvx_l3_book_add_order(book, 1, 100.0, 1.0, 0);
  lrvx_l3_book_add_order(book, 2, 101.0, 0.5, 1);

  double p = 0;
  EXPECT_EQ(lrvx_l3_book_best_bid(book, &p), 1);
  EXPECT_NEAR(p, 100.0, 0.01);

  EXPECT_EQ(lrvx_l3_book_best_ask(book, &p), 1);
  EXPECT_NEAR(p, 101.0, 0.01);

  lrvx_l3_book_remove_order(book, 1);
  EXPECT_EQ(lrvx_l3_book_best_bid(book, &p), 0);

  lrvx_l3_book_destroy(book);
}

// ============================================================
// Composite book
// ============================================================

TEST(CapiCompositeBookTest, ApplySnapshotThenQuery)
{
  LrvxCompositeBookHandle book = lrvx_composite_book_create();
  ASSERT_NE(book, nullptr);

  double p = 0, q = 0;
  EXPECT_EQ(lrvx_composite_book_best_bid(book, 1, &p, &q), 0);

  double bid_p[] = {100.0};
  double bid_q[] = {1.5};
  double ask_p[] = {100.02};
  double ask_q[] = {0.5};
  lrvx_composite_book_apply_snapshot(book, /*exchange=*/1, /*symbol=*/1, bid_p, bid_q, 1, ask_p,
                                     ask_q, 1, /*recv_ns=*/1'000);

  EXPECT_EQ(lrvx_composite_book_best_bid(book, 1, &p, &q), 1);
  EXPECT_NEAR(p, 100.0, 0.001);
  EXPECT_NEAR(q, 1.5, 0.001);

  EXPECT_EQ(lrvx_composite_book_best_ask(book, 1, &p, &q), 1);
  EXPECT_NEAR(p, 100.02, 0.001);

  lrvx_composite_book_destroy(book);
}

TEST(CapiCompositeBookTest, BidOnlyDeltaDoesNotWipeAskSide)
{
  // Same contract as the C++ CompositeBookMatrix this wraps
  // (CompositeBookMatrixTest.BidOnlyDeltaDoesNotWipeAskSide): a delta that
  // carries only the bid side must leave a previously-set ask side intact,
  // not zero it out.
  LrvxCompositeBookHandle book = lrvx_composite_book_create();
  ASSERT_NE(book, nullptr);

  double bid_p[] = {100.0};
  double bid_q[] = {1.0};
  double ask_p[] = {100.05};
  double ask_q[] = {2.0};
  lrvx_composite_book_apply_snapshot(book, 1, 7, bid_p, bid_q, 1, ask_p, ask_q, 1, 0);

  double new_bid_p[] = {100.01};
  double new_bid_q[] = {3.0};
  lrvx_composite_book_apply_delta(book, 1, 7, new_bid_p, new_bid_q, 1, nullptr, nullptr, 0, 0);

  double p = 0, q = 0;
  EXPECT_EQ(lrvx_composite_book_best_bid(book, 7, &p, &q), 1);
  EXPECT_NEAR(p, 100.01, 0.001);

  EXPECT_EQ(lrvx_composite_book_best_ask(book, 7, &p, &q), 1);
  EXPECT_NEAR(p, 100.05, 0.001);  // unchanged by the bid-only delta

  lrvx_composite_book_destroy(book);
}

TEST(CapiCompositeBookTest, ArbitrageAcrossExchanges)
{
  LrvxCompositeBookHandle book = lrvx_composite_book_create();
  ASSERT_NE(book, nullptr);

  double bid_p1[] = {101.0};
  double bid_q1[] = {1.0};
  double ask_p1[] = {101.5};
  double ask_q1[] = {1.0};
  lrvx_composite_book_apply_snapshot(book, /*exchange=*/1, /*symbol=*/3, bid_p1, bid_q1, 1, ask_p1,
                                     ask_q1, 1, 0);

  // A second exchange bids above the first exchange's ask -- an arbitrage.
  double bid_p2[] = {102.0};
  double bid_q2[] = {1.0};
  double ask_p2[] = {103.0};
  double ask_q2[] = {1.0};
  lrvx_composite_book_apply_snapshot(book, /*exchange=*/2, /*symbol=*/3, bid_p2, bid_q2, 1, ask_p2,
                                     ask_q2, 1, 0);

  EXPECT_EQ(lrvx_composite_book_has_arb(book, 3), 1);

  lrvx_composite_book_destroy(book);
}

// ============================================================
// Order tracker
// ============================================================

TEST(CapiOrderTrackerTest, Lifecycle)
{
  LrvxOrderTrackerHandle tracker = lrvx_order_tracker_create();
  ASSERT_NE(tracker, nullptr);

  EXPECT_EQ(lrvx_order_tracker_active_count(tracker), 0u);

  lrvx_order_tracker_on_submitted(tracker, 1, 1, 0, 100.0, 1.0);
  EXPECT_EQ(lrvx_order_tracker_active_count(tracker), 1u);
  EXPECT_EQ(lrvx_order_tracker_is_active(tracker, 1), 1);

  lrvx_order_tracker_on_filled(tracker, 1, 1.0);
  EXPECT_EQ(lrvx_order_tracker_is_active(tracker, 1), 0);
  EXPECT_EQ(lrvx_order_tracker_active_count(tracker), 0u);

  lrvx_order_tracker_destroy(tracker);
}

// ============================================================
// Replay book reads (parity with Python; same C path used by Node/Codon/QuickJS)
// ============================================================

TEST(CapiReplayTest, ReadBboAndBookUpdates)
{
  using namespace lrvx::replay;

  auto dir = std::filesystem::temp_directory_path() / "lrvx_test_capi_replay";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  constexpr int kEvents = 10;
  constexpr uint16_t kBidCount = 3;
  constexpr uint16_t kAskCount = 4;

  // Write 10 book updates via the C++ writer.
  {
    WriterConfig wcfg{.output_dir = dir};
    BinaryLogWriter writer(wcfg);

    for (int i = 0; i < kEvents; ++i)
    {
      BookRecordHeader header{};
      header.exchange_ts_ns = 1000000000LL + i * 1000000LL;
      header.recv_ts_ns = header.exchange_ts_ns + 100;
      header.seq = 1000 + i;
      header.symbol_id = 7;
      header.bid_count = kBidCount;
      header.ask_count = kAskCount;
      header.type = (i == 0) ? 0 : 1;  // 0=snapshot, 1=delta

      std::vector<BookLevel> bids(kBidCount);
      std::vector<BookLevel> asks(kAskCount);
      for (uint16_t j = 0; j < kBidCount; ++j)
      {
        bids[j] = {(50000LL - j) * 1000000LL, (j + 1LL) * 1000000LL};
      }
      for (uint16_t j = 0; j < kAskCount; ++j)
      {
        asks[j] = {(50001LL + j) * 1000000LL, (j + 1LL) * 1000000LL};
      }

      EXPECT_TRUE(writer.writeBook(header, bids, asks));
    }
    writer.close();
  }

  // BBO read.
  LrvxDataReaderHandle r = lrvx_data_reader_create(dir.string().c_str());
  ASSERT_NE(r, nullptr);

  uint64_t bbo_count = lrvx_data_reader_read_bbo(r, nullptr, 0);
  EXPECT_EQ(bbo_count, static_cast<uint64_t>(kEvents));

  std::vector<LrvxBBO> bbos(bbo_count);
  uint64_t got = lrvx_data_reader_read_bbo(r, bbos.data(), bbo_count);
  EXPECT_EQ(got, bbo_count);
  for (uint64_t i = 0; i < got; ++i)
  {
    EXPECT_EQ(bbos[i].symbol_id, 7u);
    EXPECT_EQ(bbos[i].seq, static_cast<int64_t>(1000 + i));
    EXPECT_EQ(bbos[i].bid_price_raw, 50000LL * 1000000LL);
    EXPECT_EQ(bbos[i].ask_price_raw, 50001LL * 1000000LL);
  }

  // Full book updates (headers + flat levels).
  uint64_t total_levels = 0;
  uint64_t event_count = lrvx_data_reader_count_book_updates(r, &total_levels);
  EXPECT_EQ(event_count, static_cast<uint64_t>(kEvents));
  EXPECT_EQ(total_levels, static_cast<uint64_t>(kEvents) * (kBidCount + kAskCount));

  std::vector<LrvxBookUpdateHeader> headers(event_count);
  std::vector<LrvxLevel> levels(total_levels);
  uint64_t events_got = lrvx_data_reader_read_book_updates(
      r, headers.data(), event_count, levels.data(), total_levels);
  EXPECT_EQ(events_got, event_count);

  for (uint64_t i = 0; i < events_got; ++i)
  {
    const auto& h = headers[i];
    EXPECT_EQ(h.symbol_id, 7u);
    EXPECT_EQ(h.bid_count, kBidCount);
    EXPECT_EQ(h.ask_count, kAskCount);
    EXPECT_EQ(h.level_offset, i * (kBidCount + kAskCount));

    for (uint16_t k = 0; k < kBidCount; ++k)
    {
      EXPECT_EQ(levels[h.level_offset + k].side, 0);
    }
    for (uint16_t k = 0; k < kAskCount; ++k)
    {
      EXPECT_EQ(levels[h.level_offset + kBidCount + k].side, 1);
    }
  }

  lrvx_data_reader_destroy(r);
  std::filesystem::remove_all(dir);
}

namespace
{
std::vector<uint8_t> readEventTypes(const std::filesystem::path& dir,
                                    std::vector<LrvxBookUpdateHeader>* headers_out = nullptr,
                                    std::vector<LrvxLevel>* levels_out = nullptr)
{
  LrvxDataReaderHandle r = lrvx_data_reader_create(dir.string().c_str());
  EXPECT_NE(r, nullptr);
  uint64_t total_levels = 0;
  const uint64_t n = lrvx_data_reader_count_book_updates(r, &total_levels);
  std::vector<LrvxBookUpdateHeader> headers(n);
  std::vector<LrvxLevel> levels(total_levels);
  lrvx_data_reader_read_book_updates(r, headers.data(), n, levels.data(), total_levels);
  lrvx_data_reader_destroy(r);
  std::vector<uint8_t> types;
  for (const auto& h : headers)
  {
    types.push_back(h.event_type);
  }
  if (headers_out)
  {
    *headers_out = headers;
  }
  if (levels_out)
  {
    *levels_out = levels;
  }
  return types;
}
}  // namespace

// The single writer takes the recorder's byte (1 snapshot, 0 delta, 2 top);
// the reader returns the record byte (0, 1, 2) and the batched writer takes
// that back, so a read and a write_books keep every row's type.
TEST(CapiReplayTest, WriteBooksKeepsTheRecordByte)
{
  const auto base = std::filesystem::temp_directory_path() / "lrvx_test_capi_write_books";
  const auto src = base / "src";
  const auto dst = base / "dst";
  std::filesystem::remove_all(base);
  std::filesystem::create_directories(src);
  std::filesystem::create_directories(dst);

  {
    LrvxDataWriterHandle w = lrvx_data_writer_create(src.string().c_str(), 4, 0);
    ASSERT_NE(w, nullptr);
    const uint8_t kinds[] = {1, 2, 2, 0};
    for (int i = 0; i < 4; ++i)
    {
      const LrvxBookLevel bid{(100 - i) * 100000000LL, 100000000LL};
      const LrvxBookLevel ask{(101 + i) * 100000000LL, 200000000LL};
      const int64_t ts = 1000000000LL + i;
      EXPECT_EQ(lrvx_data_writer_write_book(w, ts, ts, i, 7, kinds[i], &bid, 1, &ask, 1), 1);
    }
    lrvx_data_writer_close(w);
    lrvx_data_writer_destroy(w);
  }

  std::vector<LrvxBookUpdateHeader> headers;
  std::vector<LrvxLevel> levels;
  EXPECT_EQ(readEventTypes(src, &headers, &levels), (std::vector<uint8_t>{0, 2, 2, 1}));

  // A frame type is not a record byte: the row is not written.
  auto extra = headers.back();
  extra.event_type = 3;
  headers.push_back(extra);

  {
    LrvxDataWriterHandle w = lrvx_data_writer_create(dst.string().c_str(), 4, 0);
    ASSERT_NE(w, nullptr);
    EXPECT_EQ(lrvx_data_writer_write_books(w, headers.data(), headers.size(), levels.data(),
                                           levels.size()),
              4u);
    lrvx_data_writer_close(w);
    lrvx_data_writer_destroy(w);
  }

  std::vector<LrvxBookUpdateHeader> copied;
  std::vector<LrvxLevel> copied_levels;
  EXPECT_EQ(readEventTypes(dst, &copied, &copied_levels), (std::vector<uint8_t>{0, 2, 2, 1}));
  ASSERT_EQ(copied_levels.size(), 8u);
  EXPECT_EQ(copied_levels[2].price_raw, 99 * 100000000LL);
  EXPECT_EQ(copied_levels[3].qty_raw, 200000000LL);

  std::filesystem::remove_all(base);
}

// ============================================================
// IndicatorGraph (batch)
// ============================================================

namespace
{
// Test fixture: a node fn that returns the close array * 2.
static const double* doubleClose(void* user_data, LrvxIndicatorGraphHandle g, uint32_t sym,
                                 size_t* out_len)
{
  auto* state = static_cast<std::vector<double>*>(user_data);
  size_t n = 0;
  const double* c = lrvx_indicator_graph_close(g, sym, &n);
  state->resize(n);
  for (size_t i = 0; i < n; ++i)
  {
    (*state)[i] = c[i] * 2.0;
  }
  *out_len = n;
  return state->data();
}

// dependent: returns close + parent
static const double* sumWithDouble(void* user_data, LrvxIndicatorGraphHandle g, uint32_t sym,
                                   size_t* out_len)
{
  auto* state = static_cast<std::vector<double>*>(user_data);
  size_t n = 0;
  const double* c = lrvx_indicator_graph_close(g, sym, &n);
  size_t pn = 0;
  const double* p = lrvx_indicator_graph_get(g, sym, "double_close", &pn);
  if (!p || pn != n)
  {
    *out_len = 0;
    return nullptr;
  }
  state->resize(n);
  for (size_t i = 0; i < n; ++i)
  {
    (*state)[i] = c[i] + p[i];
  }
  *out_len = n;
  return state->data();
}
}  // namespace

TEST(CapiGraphTest, BasicComputeAndDeps)
{
  auto g = lrvx_indicator_graph_create();
  ASSERT_NE(g, nullptr);

  std::vector<double> close = {1.0, 2.0, 3.0, 4.0, 5.0};
  lrvx_indicator_graph_set_bars(g, 0, close.data(), nullptr, nullptr, nullptr, close.size());

  std::vector<double> stateA, stateB;
  lrvx_indicator_graph_add_node(g, "double_close", nullptr, 0, doubleClose, &stateA);
  const char* deps[] = {"double_close"};
  lrvx_indicator_graph_add_node(g, "sum", deps, 1, sumWithDouble, &stateB);

  size_t len = 0;
  const double* out = lrvx_indicator_graph_require(g, 0, "sum", &len);
  ASSERT_NE(out, nullptr);
  ASSERT_EQ(len, 5u);
  for (size_t i = 0; i < 5; ++i)
  {
    EXPECT_NEAR(out[i], close[i] * 3.0, 1e-12);
  }

  // get on cached node returns the same pointer.
  size_t cl = 0;
  const double* cached = lrvx_indicator_graph_get(g, 0, "double_close", &cl);
  ASSERT_NE(cached, nullptr);
  EXPECT_EQ(cl, 5u);

  // Unknown node -> nullptr.
  size_t l2 = 999;
  const double* missing = lrvx_indicator_graph_require(g, 0, "nope", &l2);
  EXPECT_EQ(missing, nullptr);
  EXPECT_EQ(l2, 0u);

  lrvx_indicator_graph_destroy(g);
}

// ============================================================
// StreamingIndicatorGraph (C API)
// ============================================================

TEST(CapiStreamingGraphTest, StepAndCurrent)
{
  auto sg = lrvx_streaming_graph_create();
  ASSERT_NE(sg, nullptr);

  std::vector<double> stateA, stateB;
  lrvx_streaming_graph_add_node(sg, "double_close", nullptr, 0, doubleClose, &stateA);
  const char* deps[] = {"double_close"};
  lrvx_streaming_graph_add_node(sg, "sum", deps, 1, sumWithDouble, &stateB);

  // Before any steps current returns NaN.
  lrvx_clear_last_error();
  EXPECT_TRUE(std::isnan(lrvx_streaming_graph_current(sg, 0, "double_close")));
  EXPECT_EQ(lrvx_last_error_code(), 0);
  EXPECT_EQ(lrvx_streaming_graph_bar_count(sg, 0), 0u);

  // An unknown name is NaN with a reason, which a good call leaves in place.
  EXPECT_TRUE(std::isnan(lrvx_streaming_graph_current(sg, 0, "double_clos")));
  EXPECT_NE(std::string(lrvx_last_error_message()).find("E_GRAPH_001"), std::string::npos);
  EXPECT_TRUE(std::isnan(lrvx_streaming_graph_current(sg, 0, "double_close")));
  EXPECT_NE(std::string(lrvx_last_error_message()).find("E_GRAPH_001"), std::string::npos);
  lrvx_clear_last_error();
  EXPECT_TRUE(std::isnan(lrvx_streaming_graph_current(sg, 0, "double_close")));
  EXPECT_EQ(lrvx_last_error_code(), 0);

  std::vector<double> closes = {1.0, 2.0, 3.0, 4.0, 5.0};
  for (size_t i = 0; i < closes.size(); ++i)
  {
    double c = closes[i];
    lrvx_streaming_graph_step(sg, 0, c, c, c, c, 0.0);
    EXPECT_EQ(lrvx_streaming_graph_bar_count(sg, 0), i + 1);

    // double_close node: returns close * 2 for the last bar
    EXPECT_NEAR(lrvx_streaming_graph_current(sg, 0, "double_close"), c * 2.0, 1e-12);
    // sum node: returns close + double_close = close * 3
    EXPECT_NEAR(lrvx_streaming_graph_current(sg, 0, "sum"), c * 3.0, 1e-12);
  }

  lrvx_streaming_graph_destroy(sg);
}

TEST(CapiStreamingGraphTest, ParityWithBatch)
{
  // Verify streaming current values after N steps == batch result[N-1].
  std::vector<double> stateA, stateB;

  auto sg = lrvx_streaming_graph_create();
  lrvx_streaming_graph_add_node(sg, "double_close", nullptr, 0, doubleClose, &stateA);
  const char* deps[] = {"double_close"};
  lrvx_streaming_graph_add_node(sg, "sum", deps, 1, sumWithDouble, &stateB);

  std::vector<double> closes = {10.0, 20.0, 30.0, 40.0, 50.0};
  for (double c : closes)
  {
    lrvx_streaming_graph_step(sg, 0, c, c, c, c, 0.0);
  }

  // Batch run on the same data.
  std::vector<double> batchStateA, batchStateB;
  auto bg = lrvx_indicator_graph_create();
  lrvx_indicator_graph_add_node(bg, "double_close", nullptr, 0, doubleClose, &batchStateA);
  lrvx_indicator_graph_add_node(bg, "sum", deps, 1, sumWithDouble, &batchStateB);
  lrvx_indicator_graph_set_bars(bg, 0, closes.data(), nullptr, nullptr, nullptr, closes.size());

  size_t len = 0;
  const double* batchSum = lrvx_indicator_graph_require(bg, 0, "sum", &len);
  ASSERT_EQ(len, closes.size());

  // Streaming current == batch last element.
  EXPECT_NEAR(lrvx_streaming_graph_current(sg, 0, "sum"), batchSum[len - 1], 1e-12);

  lrvx_indicator_graph_destroy(bg);
  lrvx_streaming_graph_destroy(sg);
}

TEST(CapiStreamingGraphTest, Reset)
{
  std::vector<double> stateA;
  auto sg = lrvx_streaming_graph_create();
  lrvx_streaming_graph_add_node(sg, "double_close", nullptr, 0, doubleClose, &stateA);

  lrvx_streaming_graph_step(sg, 0, 5.0, 5.0, 5.0, 5.0, 0.0);
  EXPECT_NEAR(lrvx_streaming_graph_current(sg, 0, "double_close"), 10.0, 1e-12);
  EXPECT_EQ(lrvx_streaming_graph_bar_count(sg, 0), 1u);

  lrvx_streaming_graph_reset(sg, 0);
  EXPECT_EQ(lrvx_streaming_graph_bar_count(sg, 0), 0u);
  EXPECT_TRUE(std::isnan(lrvx_streaming_graph_current(sg, 0, "double_close")));

  // Can resume stepping after reset.
  lrvx_streaming_graph_step(sg, 0, 7.0, 7.0, 7.0, 7.0, 0.0);
  EXPECT_NEAR(lrvx_streaming_graph_current(sg, 0, "double_close"), 14.0, 1e-12);

  lrvx_streaming_graph_destroy(sg);
}

// ============================================================
// Indicator nodes of both graphs (C API)
// ============================================================

namespace
{
namespace cases = lrvx::test_streaming;

constexpr uint32_t kBarFields[] = {LRVX_BAR_FIELD_CLOSE, LRVX_BAR_FIELD_HIGH, LRVX_BAR_FIELD_LOW,
                                   LRVX_BAR_FIELD_VOLUME};

// Every value is a multiple of 0.25, which a fixed-point price holds exactly,
// so a node reads the same numbers as an indicator fed from these vectors.
struct NodeBars
{
  std::vector<double> close, high, low, volume;

  explicit NodeBars(size_t n)
  {
    for (size_t i = 0; i < n; ++i)
    {
      close.push_back(100.0 + 0.25 * static_cast<double>((7 * i * i + 3 * i) % 41));
      high.push_back(close[i] + 0.25 * static_cast<double>(1 + i % 5));
      low.push_back(close[i] - 0.25 * static_cast<double>(1 + i % 3));
      volume.push_back(10.0 + 0.25 * static_cast<double>(5 * i % 23));
    }
  }

  size_t size() const { return close.size(); }

  const std::vector<double>& field(uint32_t code) const
  {
    const std::vector<double>* fields[] = {&close, &high, &low, &volume};
    return *fields[code];
  }

  void setOn(LrvxIndicatorGraphHandle g, uint32_t symbol) const
  {
    lrvx_indicator_graph_set_bars(g, symbol, close.data(), high.data(), low.data(), volume.data(),
                                  size());
  }

  void step(LrvxStreamingGraphHandle sg, uint32_t symbol, size_t i) const
  {
    lrvx_streaming_graph_step(sg, symbol, close[i], high[i], low[i], close[i], volume[i]);
  }
};

LrvxStreamingIndicatorHandle makeIndicator(const std::string& snake)
{
  const auto& args = cases::kCases.at(snake);
  return lrvx_streaming_indicator_create(snake.c_str(), args.data(),
                                         static_cast<uint32_t>(args.size()));
}

// The indicators that read one series, or those that read several.
std::vector<cases::Row> registryRows(bool oneSeries)
{
  std::vector<cases::Row> out;
  for (const auto& row : cases::kRegistry)
  {
    const std::string kind = row.kind;
    if ((kind == "SingleInput" || kind == "MultiOutput") == oneSeries)
    {
      out.push_back(row);
    }
  }
  return out;
}

// value() of a new indicator after each number of `input`.
std::vector<double> valuesOver(const std::string& snake, const std::vector<double>& input)
{
  LrvxStreamingIndicatorHandle h = makeIndicator(snake);
  std::vector<double> out;
  for (double v : input)
  {
    lrvx_streaming_indicator_update(h, v);
    out.push_back(lrvx_streaming_indicator_value(h));
  }
  lrvx_streaming_indicator_destroy(h);
  return out;
}

// Bit for bit; any NaN equals any NaN.
bool sameValue(double a, double b)
{
  return (std::isnan(a) && std::isnan(b)) || cases::bits(a) == cases::bits(b);
}

::testing::AssertionResult nodeHolds(LrvxIndicatorGraphHandle g, uint32_t symbol, const char* name,
                                     const std::vector<double>& expected)
{
  size_t len = 0;
  const double* out = lrvx_indicator_graph_require(g, symbol, name, &len);
  if (len != expected.size() || (out == nullptr && len > 0))
  {
    return ::testing::AssertionFailure()
           << name << " has " << len << " values instead of " << expected.size();
  }
  for (size_t i = 0; i < len; ++i)
  {
    if (!sameValue(out[i], expected[i]))
    {
      return ::testing::AssertionFailure()
             << name << "[" << i << "] is " << out[i] << " instead of " << expected[i];
    }
  }
  return ::testing::AssertionSuccess();
}
}  // namespace

TEST(CapiGraphIndicatorTest, EveryRowAndSourceGivesTheValuesOfTheIndicator)
{
  const NodeBars bars(120);
  for (const auto& row : registryRows(true))
  {
    SCOPED_TRACE(row.snake);
    auto g = lrvx_indicator_graph_create();
    auto sg = lrvx_streaming_graph_create();
    LrvxStreamingIndicatorHandle h = makeIndicator(row.snake);
    std::vector<double> expected[4];
    for (uint32_t field : kBarFields)
    {
      const auto node = std::to_string(field);
      ASSERT_EQ(lrvx_indicator_graph_add_indicator(g, node.c_str(), h, field), 1);
      ASSERT_EQ(lrvx_indicator_graph_add_indicator(sg, node.c_str(), h, field), 1);
      expected[field] = valuesOver(row.snake, bars.field(field));
      EXPECT_GT(std::count_if(expected[field].begin(), expected[field].end(),
                              [](double v)
                              { return std::isfinite(v); }),
                60);
    }
    lrvx_streaming_indicator_destroy(h);

    bars.setOn(g, 0);
    for (uint32_t field : kBarFields)
    {
      EXPECT_TRUE(nodeHolds(g, 0, std::to_string(field).c_str(), expected[field]));
    }
    for (size_t i = 0; i < bars.size(); ++i)
    {
      bars.step(sg, 0, i);
      for (uint32_t field : kBarFields)
      {
        const double current = lrvx_streaming_graph_current(sg, 0, std::to_string(field).c_str());
        ASSERT_TRUE(sameValue(current, expected[field][i]))
            << "source " << field << ", bar " << i << ": " << current << " instead of "
            << expected[field][i];
      }
    }
    lrvx_streaming_graph_destroy(sg);
    lrvx_indicator_graph_destroy(g);
  }
}

TEST(CapiGraphIndicatorTest, TheNodeIsACopyInTheInitialState)
{
  const NodeBars bars(120);
  for (const auto& row : registryRows(true))
  {
    SCOPED_TRACE(row.snake);
    const auto expected = valuesOver(row.snake, bars.close);
    LrvxStreamingIndicatorHandle h = makeIndicator(row.snake);
    for (double v : bars.volume)
    {
      lrvx_streaming_indicator_update(h, v);
    }
    const double value = lrvx_streaming_indicator_value(h);

    auto g = lrvx_indicator_graph_create();
    auto sg = lrvx_streaming_graph_create();
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(g, "x", h, LRVX_BAR_FIELD_CLOSE), 1);
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(sg, "x", h, LRVX_BAR_FIELD_CLOSE), 1);

    for (size_t i = 0; i < bars.size(); ++i)
    {
      if (i == 40)
      {
        EXPECT_TRUE(sameValue(lrvx_streaming_indicator_value(h), value));
        EXPECT_EQ(lrvx_streaming_indicator_count(h), bars.size());
        lrvx_streaming_indicator_update(h, 1e6);
      }
      else if (i == 60)
      {
        lrvx_streaming_indicator_reset(h);
      }
      else if (i == 80)
      {
        lrvx_streaming_indicator_destroy(h);
      }
      bars.step(sg, 0, i);
      ASSERT_TRUE(sameValue(lrvx_streaming_graph_current(sg, 0, "x"), expected[i])) << "bar " << i;
    }
    bars.setOn(g, 0);
    EXPECT_TRUE(nodeHolds(g, 0, "x", expected));
    lrvx_streaming_graph_destroy(sg);
    lrvx_indicator_graph_destroy(g);
  }
}

TEST(CapiGraphIndicatorTest, ARefusedCallSaysWhyAndLeavesTheGraphAsItWas)
{
  const NodeBars bars(30);
  const auto sma = valuesOver("sma", bars.high);
  const auto ema = valuesOver("ema", bars.close);
  LrvxStreamingIndicatorHandle hSma = makeIndicator("sma");
  LrvxStreamingIndicatorHandle hEma = makeIndicator("ema");
  auto g = lrvx_indicator_graph_create();
  auto sg = lrvx_streaming_graph_create();

  struct Refused
  {
    LrvxIndicatorGraphHandle graph;
    const char* name;
    LrvxStreamingIndicatorHandle indicator;
    uint32_t source;
    int code;
    std::string reason;
  };
  std::vector<LrvxStreamingIndicatorHandle> severalSeries;
  for (LrvxIndicatorGraphHandle graph : {g, sg})
  {
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(graph, "kept", hSma, LRVX_BAR_FIELD_HIGH), 1);
    std::vector<Refused> calls = {
        {nullptr, "new", hEma, LRVX_BAR_FIELD_CLOSE, 1, "null"},
        {graph, nullptr, hEma, LRVX_BAR_FIELD_CLOSE, 1, "name"},
        {graph, "new", nullptr, LRVX_BAR_FIELD_CLOSE, 1, "indicator"},
        {graph, "kept", nullptr, LRVX_BAR_FIELD_CLOSE, 1, "indicator"},
        {graph, "new", hEma, 4, 2, "got 4"},
        {graph, "kept", hEma, 4, 2, "got 4"},
        {graph, "new", hEma, 256, 2, "got 256"},
        {graph, "new", hEma, UINT32_MAX, 2, "got 4294967295"},
    };
    for (const auto& row : registryRows(false))
    {
      severalSeries.push_back(makeIndicator(row.snake));
      for (const char* name : {"new", "kept"})
      {
        calls.push_back({graph, name, severalSeries.back(), LRVX_BAR_FIELD_CLOSE, 2,
                         std::string(row.snake) + " reads "});
      }
    }
    if (graph == g)
    {
      bars.setOn(g, 0);
    }
    else
    {
      for (size_t i = 0; i < bars.size(); ++i)
      {
        bars.step(sg, 0, i);
      }
    }

    for (const Refused& call : calls)
    {
      SCOPED_TRACE(call.reason);
      lrvx_clear_last_error();
      EXPECT_EQ(lrvx_indicator_graph_add_indicator(call.graph, call.name, call.indicator,
                                                   call.source),
                0);
      EXPECT_EQ(lrvx_last_error_code(), call.code);
      const std::string message = lrvx_last_error_message();
      EXPECT_NE(message.find("lrvx_indicator_graph_add_indicator"), std::string::npos) << message;
      EXPECT_NE(message.find(call.reason), std::string::npos) << message;

      size_t len = 1;
      EXPECT_EQ(lrvx_indicator_graph_require(graph, 0, "new", &len), nullptr);
      EXPECT_EQ(len, 0u);
      lrvx_indicator_graph_invalidate(graph, 0);
      EXPECT_TRUE(nodeHolds(graph, 0, "kept", sma));
    }
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(graph, "new", hEma, LRVX_BAR_FIELD_CLOSE), 1);
    EXPECT_TRUE(nodeHolds(graph, 0, "new", ema));
  }

  lrvx_clear_last_error();
  for (auto h : severalSeries)
  {
    lrvx_streaming_indicator_destroy(h);
  }
  lrvx_streaming_indicator_destroy(hEma);
  lrvx_streaming_indicator_destroy(hSma);
  lrvx_streaming_graph_destroy(sg);
  lrvx_indicator_graph_destroy(g);
}

TEST(CapiGraphIndicatorTest, ATakenNameReplacesTheNode)
{
  const NodeBars bars(30);
  LrvxStreamingIndicatorHandle hSma = makeIndicator("sma");
  LrvxStreamingIndicatorHandle hEma = makeIndicator("ema");
  auto g = lrvx_indicator_graph_create();
  auto sg = lrvx_streaming_graph_create();
  for (LrvxIndicatorGraphHandle graph : {g, sg})
  {
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(graph, "x", hSma, LRVX_BAR_FIELD_HIGH), 1);
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(graph, "x", hEma, LRVX_BAR_FIELD_CLOSE), 1);
  }
  bars.setOn(g, 0);
  for (size_t i = 0; i < bars.size(); ++i)
  {
    bars.step(sg, 0, i);
  }
  const auto ema = valuesOver("ema", bars.close);
  EXPECT_TRUE(nodeHolds(g, 0, "x", ema));
  EXPECT_TRUE(nodeHolds(sg, 0, "x", ema));
  lrvx_streaming_indicator_destroy(hEma);
  lrvx_streaming_indicator_destroy(hSma);
  lrvx_streaming_graph_destroy(sg);
  lrvx_indicator_graph_destroy(g);
}

TEST(CapiGraphIndicatorTest, SymbolsAreSeparateAndResetStartsOver)
{
  const NodeBars bars(120);
  LrvxStreamingIndicatorHandle h = makeIndicator("ema");
  auto sg = lrvx_streaming_graph_create();
  ASSERT_EQ(lrvx_indicator_graph_add_indicator(sg, "ema", h, LRVX_BAR_FIELD_CLOSE), 1);
  lrvx_streaming_indicator_destroy(h);

  std::vector<double> fed[2];
  for (size_t i = 0; i < bars.size(); ++i)
  {
    if (i == 60)
    {
      lrvx_streaming_graph_reset(sg, 0);
      fed[0].clear();
      EXPECT_TRUE(std::isnan(lrvx_streaming_graph_current(sg, 0, "ema")));
    }
    else if (i == 90)
    {
      lrvx_streaming_graph_reset_all(sg);
      fed[0].clear();
      fed[1].clear();
    }
    const uint32_t symbol = i % 3 == 0 ? 1 : 0;
    bars.step(sg, symbol, i);
    fed[symbol].push_back(bars.close[i]);
    for (uint32_t s : {0u, 1u})
    {
      ASSERT_TRUE(nodeHolds(sg, s, "ema", valuesOver("ema", fed[s])))
          << "symbol " << s << " after bar " << i;
    }
  }
  lrvx_streaming_graph_destroy(sg);
}

TEST(CapiGraphIndicatorTest, ADependentNodeReadsItsValues)
{
  const NodeBars bars(40);
  const auto sma = valuesOver("sma", bars.high);
  LrvxStreamingIndicatorHandle h = makeIndicator("sma");
  auto g = lrvx_indicator_graph_create();
  auto sg = lrvx_streaming_graph_create();
  std::vector<double> state;
  // sumWithDouble adds the close to the node of this name.
  const char* deps[] = {"double_close"};
  for (LrvxIndicatorGraphHandle graph : {g, sg})
  {
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(graph, deps[0], h, LRVX_BAR_FIELD_HIGH), 1);
    lrvx_indicator_graph_add_node(graph, "sum", deps, 1, sumWithDouble, &state);
  }
  lrvx_streaming_indicator_destroy(h);

  std::vector<double> expected;
  for (size_t i = 0; i < bars.size(); ++i)
  {
    expected.push_back(bars.close[i] + sma[i]);
    bars.step(sg, 0, i);
    ASSERT_TRUE(sameValue(lrvx_streaming_graph_current(sg, 0, "sum"), expected[i])) << "bar " << i;
  }
  bars.setOn(g, 0);
  EXPECT_TRUE(nodeHolds(g, 0, "sum", expected));
  lrvx_streaming_graph_destroy(sg);
  lrvx_indicator_graph_destroy(g);
}

// The series and the results the graph keeps are written over between steps.
// A step that built the series again, or ran the indicator over them again,
// would lose these marks or return a value computed from them.
TEST(CapiGraphIndicatorTest, AStepComputesTheNewBarOnly)
{
  constexpr double kMark = -7.0;
  const NodeBars bars(120);
  for (const auto& row : registryRows(true))
  {
    SCOPED_TRACE(row.snake);
    const auto expected = valuesOver(row.snake, bars.close);
    LrvxStreamingIndicatorHandle h = makeIndicator(row.snake);
    auto sg = lrvx_streaming_graph_create();
    ASSERT_EQ(lrvx_indicator_graph_add_indicator(sg, "x", h, LRVX_BAR_FIELD_CLOSE), 1);
    lrvx_streaming_indicator_destroy(h);

    for (size_t i = 0; i < bars.size(); ++i)
    {
      bars.step(sg, 0, i);
      ASSERT_TRUE(sameValue(lrvx_streaming_graph_current(sg, 0, "x"), expected[i])) << "bar " << i;
      size_t closes = 0;
      size_t values = 0;
      auto* close = const_cast<double*>(lrvx_streaming_graph_close(sg, 0, &closes));
      auto* value = const_cast<double*>(lrvx_indicator_graph_require(sg, 0, "x", &values));
      ASSERT_EQ(closes, i + 1);
      ASSERT_EQ(values, i + 1);
      ASSERT_EQ(std::count(close, close + i, kMark), static_cast<std::ptrdiff_t>(i));
      ASSERT_EQ(std::count(value, value + i, kMark), static_cast<std::ptrdiff_t>(i));
      close[i] = kMark;
      value[i] = kMark;
    }
    lrvx_streaming_graph_destroy(sg);
  }
}

// ============================================================
// ABI version
// ============================================================

// The ABI number is what a consumer loading the shared library compares
// against before it trusts a struct layout, and the only test that touched it
// compared the macro with the function the same header compiled -- true
// whatever the number says. Anchoring it to a shape the header itself declares
// makes the number falsifiable: LrvxBar gained close_reason at 3, so a header
// that has the field and calls itself 2 is describing a struct it does not
// have. LrvxBookSnapshot gained has_bid and has_ask at 4, by the same rule.
template <typename T>
concept LrvxBarCarriesCloseReason = requires(T bar) { bar.close_reason; };

template <typename T>
concept LrvxBookSnapshotCarriesPresence = requires(T snap) {
  snap.has_bid;
  snap.has_ask;
};

TEST(CapiAbiVersion, TheNumberMovedWithTheStructShape)
{
  EXPECT_EQ(lrvx_capi_abi_version(), LRVX_CAPI_ABI_VERSION);
  EXPECT_GT(lrvx_capi_abi_version(), 0u);

  if constexpr (LrvxBarCarriesCloseReason<LrvxBar>)
  {
    EXPECT_GE(lrvx_capi_abi_version(), 3u)
        << "LrvxBar carries close_reason, which is the change ABI 3 names; a "
           "library reporting "
        << lrvx_capi_abi_version()
        << " tells a consumer to read the struct it had before the field existed";
  }
  else
  {
    EXPECT_LT(lrvx_capi_abi_version(), 3u)
        << "the header claims ABI 3 or later but LrvxBar has no close_reason";
  }

  if constexpr (LrvxBookSnapshotCarriesPresence<LrvxBookSnapshot>)
  {
    EXPECT_GE(lrvx_capi_abi_version(), 4u)
        << "LrvxBookSnapshot carries has_bid and has_ask, which is the change ABI 4 "
           "names; a library reporting "
        << lrvx_capi_abi_version()
        << " tells a consumer to read the struct it had before the flags existed";
  }
  else
  {
    EXPECT_LT(lrvx_capi_abi_version(), 4u)
        << "the header claims ABI 4 or later but LrvxBookSnapshot has no presence flags";
  }
}
