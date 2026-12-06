// Sweep and walk-forward: grid coverage, determinism, stability, cancellation,
// and the shared indicator cache that keeps sweeps from recomputing columns.
#include <algorithm>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "xylovane/sweep.hpp"
#include "xylovane/synthetic.hpp"

#include "test_framework.hpp"

namespace {

using xylovane::SweepAxis;
using xylovane::SweepPoint;
using xylovane::SweepReport;
using xylovane::SweepSpec;

}  // namespace

XYLOVANE_TEST(sweep_axis_counting_is_inclusive_and_bounded) {
  XYLOVANE_CHECK_EQ((SweepAxis{8, 20, 4}.count()), std::uint64_t{4});   // 8,12,16,20
  XYLOVANE_CHECK_EQ((SweepAxis{8, 21, 4}.count()), std::uint64_t{4});   // stops at 20
  XYLOVANE_CHECK_EQ((SweepAxis{8, 8, 1}.count()), std::uint64_t{1});
  XYLOVANE_CHECK_EQ((SweepAxis{8, 7, 1}.count()), std::uint64_t{0});
  XYLOVANE_CHECK_EQ((SweepAxis{8, 20, 0}.count()), std::uint64_t{0});
  XYLOVANE_CHECK_EQ((SweepAxis{8, 20, 4}.value(2)), std::uint32_t{16});
}

XYLOVANE_TEST(sweep_scores_rank_valid_runs_and_reject_the_rest) {
  xylovane::Metrics strong;
  strong.valid = true;
  strong.fills = 10;
  strong.annualised = true;
  strong.sharpe = 1.5;

  xylovane::Metrics weak = strong;
  weak.sharpe = 0.2;

  xylovane::Metrics empty = strong;
  empty.fills = 0;

  XYLOVANE_CHECK(xylovane::sweep_score(strong) > xylovane::sweep_score(weak));
  XYLOVANE_CHECK(xylovane::sweep_score(empty) ==
                 -std::numeric_limits<double>::infinity());
  XYLOVANE_CHECK(xylovane::sweep_score(xylovane::Metrics{}) ==
                 -std::numeric_limits<double>::infinity());
}

XYLOVANE_TEST(sweep_grid_runs_every_cell_and_picks_the_best) {
  const std::string path = xylovane_test::temp_path("sweep-bars");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 7;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 30'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  SweepSpec spec;
  spec.fast = SweepAxis{4, 12, 4};   // 3 cells
  spec.slow = SweepAxis{16, 32, 8};  // 3 cells
  const std::uint64_t cells = spec.fast.count() * spec.slow.count();
  std::vector<SweepPoint> points(static_cast<std::size_t>(cells));

  xylovane::ThreadPool pool(3);
  const SweepReport report = xylovane::run_sweep(*opened.dataset, pool, spec, points);

  XYLOVANE_CHECK_EQ(report.combinations, cells);
  XYLOVANE_CHECK_EQ(report.completed, cells);
  XYLOVANE_CHECK_EQ(report.skipped, std::uint64_t{0});
  XYLOVANE_CHECK_EQ(report.invariant_violations, std::uint64_t{0});
  XYLOVANE_CHECK(report.has_best);

  // Grid positions must line up with the axes, whatever order the pool ran
  // them in.
  const std::size_t fast_cells = static_cast<std::size_t>(spec.fast.count());
  for (std::size_t i = 0; i < points.size(); ++i) {
    XYLOVANE_CHECK_EQ(points[i].fast, spec.fast.value(i % fast_cells));
    XYLOVANE_CHECK_EQ(points[i].slow, spec.slow.value(i / fast_cells));
    XYLOVANE_CHECK(points[i].status == xylovane::RunStatus::ok);
    XYLOVANE_CHECK(points[i].stability >= 0.0 && points[i].stability <= 1.0);
  }

  // The reported best really is the best score of the grid.
  const double best = xylovane::sweep_score(points[report.best].metrics);
  for (const SweepPoint& point : points) {
    XYLOVANE_CHECK(xylovane::sweep_score(point.metrics) <= best);
  }
}

XYLOVANE_TEST(sweep_results_do_not_depend_on_thread_count) {
  const std::string path = xylovane_test::temp_path("sweep-determinism");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 11;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 12'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  SweepSpec spec;
  spec.fast = SweepAxis{3, 9, 3};
  spec.slow = SweepAxis{12, 24, 6};
  const auto cells = static_cast<std::size_t>(spec.fast.count() * spec.slow.count());

  auto run = [&](std::uint32_t threads) {
    std::vector<SweepPoint> points(cells);
    xylovane::ThreadPool pool(threads);
    const xylovane::SweepReport report =
        xylovane::run_sweep(*opened.dataset, pool, spec, points);
    XYLOVANE_CHECK(report.completed == cells);
    return points;
  };
  const auto single = run(1);
  const auto many = run(4);
  XYLOVANE_CHECK_EQ(single.size(), many.size());
  for (std::size_t i = 0; i < single.size(); ++i) {
    XYLOVANE_CHECK_EQ(single[i].metrics.final_equity, many[i].metrics.final_equity);
    XYLOVANE_CHECK_EQ(single[i].metrics.fills, many[i].metrics.fills);
    XYLOVANE_CHECK_EQ(single[i].stability, many[i].stability);
  }
}

XYLOVANE_TEST(sweep_cancellation_stops_early_without_hanging) {
  const std::string path = xylovane_test::temp_path("sweep-cancel");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 2;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 20'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  SweepSpec spec;
  spec.fast = SweepAxis{2, 20, 2};
  spec.slow = SweepAxis{22, 60, 2};
  std::vector<SweepPoint> points(
      static_cast<std::size_t>(spec.fast.count() * spec.slow.count()));

  xylovane::ThreadPool pool(2);
  pool.request_cancel();
  const SweepReport report = xylovane::run_sweep(*opened.dataset, pool, spec, points);
  XYLOVANE_CHECK(report.cancelled);
  XYLOVANE_CHECK(report.completed < report.combinations);
  XYLOVANE_CHECK(!report.has_best);
  // Every unfinished cell is flagged, so a UI cannot show a default as a result.
  std::size_t flagged = 0;
  for (const SweepPoint& point : points) {
    if (point.cancelled) ++flagged;
  }
  XYLOVANE_CHECK_EQ(flagged, points.size() - report.completed);
  pool.clear_cancel();
}

XYLOVANE_TEST(walk_forward_optimises_in_sample_and_trades_out_of_sample) {
  const std::string path = xylovane_test::temp_path("walk-forward");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 5;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 24'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  xylovane::WalkForwardSpec spec;
  spec.train_rows = 6'000;
  spec.step_rows = 6'000;
  spec.holdout_rows = 6'000;
  spec.sweep.fast = SweepAxis{4, 8, 4};
  spec.sweep.slow = SweepAxis{16, 24, 8};

  xylovane::ThreadPool pool(2);
  const xylovane::WalkForwardReport report =
      xylovane::run_walk_forward(*opened.dataset, pool, spec);

  // 24000 rows, 6000 train + 6000 holdout, step 6000: windows at 0, 6000, 12000.
  XYLOVANE_REQUIRE(report.windows.size() == 3);
  for (const auto& window : report.windows) {
    XYLOVANE_CHECK(window.ok);
    XYLOVANE_CHECK_EQ(window.train_end, window.test_begin);
    XYLOVANE_CHECK(window.test_end > window.test_begin);
    XYLOVANE_CHECK(window.fast < window.slow);
    XYLOVANE_CHECK(window.out_of_sample.valid);
  }
  XYLOVANE_CHECK(std::isfinite(report.compounded_out_of_sample));
  XYLOVANE_CHECK(report.combinations > 0);
  XYLOVANE_CHECK(report.profitable_windows <= report.windows.size());
}

XYLOVANE_TEST(walk_forward_refuses_a_dataset_shorter_than_one_window) {
  const std::string path = xylovane_test::temp_path("walk-forward-short");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 1'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  xylovane::WalkForwardSpec spec;
  spec.train_rows = 5'000;
  spec.holdout_rows = 5'000;
  xylovane::ThreadPool pool(1);
  const xylovane::WalkForwardReport report =
      xylovane::run_walk_forward(*opened.dataset, pool, spec);
  XYLOVANE_CHECK(report.windows.empty());
  XYLOVANE_CHECK_EQ(report.compounded_out_of_sample, 0.0);
}

// ------------------------------------------------- shared indicator cache --

namespace {

// The fields a sweep point is expected to reproduce bit for bit.
void check_metrics_identical(const xylovane::Metrics& a,
                             const xylovane::Metrics& b, const char* label) {
  XYLOVANE_CHECK_EQ(a.valid, b.valid);
  XYLOVANE_CHECK_EQ(a.annualised, b.annualised);
  XYLOVANE_CHECK_EQ(a.final_equity, b.final_equity);
  XYLOVANE_CHECK_EQ(a.total_return, b.total_return);
  XYLOVANE_CHECK_EQ(a.sharpe, b.sharpe);
  XYLOVANE_CHECK_EQ(a.sortino, b.sortino);
  XYLOVANE_CHECK_EQ(a.max_drawdown, b.max_drawdown);
  XYLOVANE_CHECK_EQ(a.fills, b.fills);
  XYLOVANE_CHECK_EQ(a.winning_fills, b.winning_fills);
  XYLOVANE_CHECK_EQ(a.losing_fills, b.losing_fills);
  XYLOVANE_CHECK_EQ(a.fees_paid, b.fees_paid);
  if (a.final_equity != b.final_equity) {
    xylovane_test::report_failure(__FILE__, __LINE__, std::string(label));
  }
}

}  // namespace

XYLOVANE_TEST(sweep_cache_is_bit_identical_to_uncached_evaluation) {
  const std::string path = xylovane_test::temp_path("sweep-cache-identical");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 23;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 20'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  SweepSpec spec;
  spec.fast = SweepAxis{4, 16, 4};    // 4 distinct fast periods
  spec.slow = SweepAxis{20, 44, 8};   // 4 distinct slow periods
  const auto cells = static_cast<std::size_t>(spec.fast.count() * spec.slow.count());

  auto run = [&](bool cached) {
    std::vector<SweepPoint> points(cells);
    xylovane::ThreadPool pool(3);
    SweepSpec local = spec;
    local.cache_indicators = cached;
    const SweepReport report = xylovane::run_sweep(*opened.dataset, pool, local, points);
    XYLOVANE_CHECK_EQ(report.completed, cells);
    XYLOVANE_CHECK_EQ(report.used_cache, cached);
    return std::make_pair(points, report);
  };

  const auto [cached_points, cached_report] = run(true);
  const auto [plain_points, plain_report] = run(false);

  XYLOVANE_REQUIRE(cached_points.size() == plain_points.size());
  for (std::size_t i = 0; i < cached_points.size(); ++i) {
    XYLOVANE_CHECK_EQ(cached_points[i].fast, plain_points[i].fast);
    XYLOVANE_CHECK_EQ(cached_points[i].slow, plain_points[i].slow);
    XYLOVANE_CHECK_EQ(cached_points[i].stability, plain_points[i].stability);
    XYLOVANE_CHECK_EQ(cached_points[i].status, plain_points[i].status);
    check_metrics_identical(cached_points[i].metrics, plain_points[i].metrics,
                            "cached and uncached metrics differ");
  }
  XYLOVANE_CHECK_EQ(cached_report.best, plain_report.best);
  XYLOVANE_CHECK_EQ(plain_report.cached_series, std::uint64_t{0});
}

XYLOVANE_TEST(sweep_cache_holds_one_column_per_distinct_period) {
  const std::string path = xylovane_test::temp_path("sweep-cache-shape");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 8'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  SweepSpec spec;
  spec.fast = SweepAxis{4, 12, 4};   // 4, 8, 12
  spec.slow = SweepAxis{16, 32, 8};  // 16, 24, 32
  spec.cache_indicators = true;      // opt-in, so the test asks for it
  std::vector<SweepPoint> points(9);

  xylovane::ThreadPool pool(2);
  const SweepReport report = xylovane::run_sweep(*opened.dataset, pool, spec, points);

  // Nine combinations, six distinct periods: the cache holds six columns, not
  // one pair per cell.
  XYLOVANE_CHECK(report.used_cache);
  XYLOVANE_CHECK_EQ(report.cached_series, std::uint64_t{6});
  XYLOVANE_CHECK_EQ(report.cached_bytes,
                    std::uint64_t{6} * opened.dataset->rows() * sizeof(double));
  XYLOVANE_CHECK(report.cache_build_seconds >= 0.0);
}

XYLOVANE_TEST(indicator_cache_matches_direct_computation) {
  const std::string path = xylovane_test::temp_path("cache-columns");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 5'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  const xylovane::MappedDataset& dataset = *opened.dataset;

  const std::vector<xylovane::IndicatorKey> keys{
      {xylovane::AstOp::ema, 10},
      {xylovane::AstOp::sma, 20},
      {xylovane::AstOp::boll_upper, 15},
  };
  xylovane::ThreadPool pool(2);
  xylovane::IndicatorCache cache;
  XYLOVANE_REQUIRE(cache.build(dataset, xylovane::RunMode::bars, keys, pool));
  XYLOVANE_CHECK(cache.valid());
  XYLOVANE_CHECK_EQ(cache.series_count(), std::size_t{3});
  XYLOVANE_CHECK_EQ(cache.rows(), std::size_t{dataset.rows()});

  const auto close = dataset.column_by_role<double>(xylovane::ColumnRole::price, 3);
  const auto high = dataset.column_by_role<double>(xylovane::ColumnRole::price, 1);
  const auto low = dataset.column_by_role<double>(xylovane::ColumnRole::price, 2);

  for (const xylovane::IndicatorKey& key : keys) {
    const std::span<const double> cached = cache.find(key.op, key.period);
    XYLOVANE_REQUIRE(cached.size() == dataset.rows());
    std::vector<double> direct(dataset.rows(), 0.0);
    xylovane::ArenaAllocator scratch(dataset.rows() * sizeof(double) + 4096);
    XYLOVANE_REQUIRE(xylovane::compute_indicator_column(
        key.op, key.period, close, high, low, direct, scratch));
    // Bit equality, not ==: the warm-up rows are NaN and NaN != NaN, so the
    // check compares the bytes the two paths wrote.
    XYLOVANE_CHECK(std::memcmp(cached.data(), direct.data(),
                               direct.size() * sizeof(double)) == 0);
  }

  // A key the cache was not built with is not invented.
  XYLOVANE_CHECK(cache.find(xylovane::AstOp::rsi, 14).empty());
  XYLOVANE_CHECK(cache.find(xylovane::AstOp::ema, 11).empty());

  // The cache refuses a key it cannot compute rather than storing zeros.
  xylovane::IndicatorCache refused;
  const std::vector<xylovane::IndicatorKey> invalid{{xylovane::AstOp::ema, 0}};
  XYLOVANE_CHECK(!refused.build(dataset, xylovane::RunMode::bars, invalid, pool));
  XYLOVANE_CHECK(!refused.valid());
  XYLOVANE_CHECK(refused.find(xylovane::AstOp::ema, 0).empty());
}

XYLOVANE_TEST(ast_strategy_bound_to_cache_trades_identically) {
  const std::string path = xylovane_test::temp_path("cache-strategy");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 5;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 15'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  const xylovane::MappedDataset& dataset = *opened.dataset;

  xylovane::AstProgram program = xylovane::make_ema_cross_program(7, 25);
  XYLOVANE_REQUIRE(program.valid());

  xylovane::ThreadPool pool(1);
  std::vector<xylovane::IndicatorKey> keys;
  xylovane::collect_indicator_keys(program, keys);
  XYLOVANE_CHECK_EQ(keys.size(), std::size_t{2});

  xylovane::IndicatorCache cache;
  XYLOVANE_REQUIRE(cache.build(dataset, xylovane::RunMode::bars, keys, pool));

  const xylovane::AstStrategyConfig config{};
  xylovane::AstStrategy plain(program, config);
  const xylovane::BacktestResult direct = xylovane::run_bars(dataset, plain);

  xylovane::AstStrategy bound(program, config);
  bound.bind_series(cache.source());
  const xylovane::BacktestResult shared = xylovane::run_bars(dataset, bound);

  XYLOVANE_CHECK_EQ(bound.series_count(), std::size_t{2});
  XYLOVANE_CHECK_EQ(shared.metrics.fills, direct.metrics.fills);
  XYLOVANE_CHECK(shared.metrics.fills > 0);
  check_metrics_identical(shared.metrics, direct.metrics, "bound run differs");
  XYLOVANE_CHECK_EQ(shared.invariant_violations, std::uint64_t{0});
}

XYLOVANE_TEST(cache_keys_are_deduplicated_in_node_order) {
  xylovane::AstProgram program{};
  const std::uint8_t ema10 = program.indicator(xylovane::AstOp::ema, 10);
  const std::uint8_t ema10_again = program.indicator(xylovane::AstOp::ema, 10);
  const std::uint8_t rsi14 = program.indicator(xylovane::AstOp::rsi, 14);
  const std::uint8_t constant = program.number(40.0);
  XYLOVANE_REQUIRE(ema10 != xylovane::kAstInvalid);
  XYLOVANE_REQUIRE(ema10_again != xylovane::kAstInvalid);
  XYLOVANE_REQUIRE(rsi14 != xylovane::kAstInvalid);
  XYLOVANE_REQUIRE(constant != xylovane::kAstInvalid);

  std::vector<xylovane::IndicatorKey> keys;
  xylovane::collect_indicator_keys(program, keys);
  // Two EMA 10 nodes, one RSI 14 node, one number: two distinct columns, in
  // node order.
  XYLOVANE_REQUIRE(keys.size() == std::size_t{2});
  XYLOVANE_CHECK(keys[0].op == xylovane::AstOp::ema);
  XYLOVANE_CHECK_EQ(keys[0].period, std::uint16_t{10});
  XYLOVANE_CHECK(keys[1].op == xylovane::AstOp::rsi);
  XYLOVANE_CHECK_EQ(keys[1].period, std::uint16_t{14});
}
