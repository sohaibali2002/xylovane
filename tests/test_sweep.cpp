// Sweep and walk-forward: grid coverage, determinism, stability, cancellation.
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
