// Grid sweep and walk-forward, both on the work-stealing pool.
//
// What a sweep is here: every point of a two-dimensional grid of EMA periods
// (fast x slow) is one independent backtest over the same dataset. The grid is
// cheap to describe and the results are ordered by grid position, not by
// completion, so a sweep is reproducible sample for sample.
//
// How it is parallelised: the pool runs `lanes` worker jobs, each pulling the
// next combination index from one atomic cursor. Work is therefore spread
// dynamically (a slow combination does not hold up a lane), the number of
// submitted jobs is bounded by the pool size rather than the grid size, and
// each worker keeps one arena alive across every combination it runs. That is
// what makes a thousand-run sweep allocate once per worker instead of once per
// run.
//
// What a sweep is NOT: an optimisation. The best point of a grid is the maximum
// of N noisy estimates, and the deflated Sharpe ratio (validation.hpp) is what
// turns "best of 900" into a probability. Reporting the raw best Sharpe without
// that correction overstates the result, and the CLI prints both.
//
// Walk-forward splits the dataset into consecutive windows: optimise the grid
// on a window, then trade the *next* stretch with the winning parameters and
// discard the in-sample numbers. The stitched out-of-sample return is the only
// number in this file that claims to be predictive at all, and it is still one
// path through one synthetic market model.
#pragma once

#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

#include "xylovane/engine.hpp"
#include "xylovane/strategy_ast.hpp"
#include "xylovane/thread_pool.hpp"
#include "xylovane/validation.hpp"

namespace xylovane {

// Inclusive numeric range with a step: first, first+step, ..., <= last.
struct SweepAxis {
  std::uint32_t first = 1;
  std::uint32_t last = 1;
  std::uint32_t step = 1;

  [[nodiscard]] std::uint64_t count() const noexcept {
    if (step == 0 || last < first) return 0;
    return (static_cast<std::uint64_t>(last) - first) / step + 1;
  }
  [[nodiscard]] std::uint32_t value(std::uint64_t index) const noexcept {
    return first + static_cast<std::uint32_t>(index * step);
  }
};

struct SweepSpec {
  SweepAxis fast{8, 20, 4};   // fast EMA period
  SweepAxis slow{26, 50, 4};  // slow EMA period
  AstStrategyConfig strategy{};
  ExecutionConfig execution{};
  RunMode mode = RunMode::bars;
  // Disable the short rules. The AST program still carries them; the strategy
  // simply will not open a short.
  bool long_only = false;
  // Hard cap on grid size, so a UI slider cannot submit a million runs. 0 =
  // no cap. Combinations that do not fit are reported as skipped (status
  // `empty_dataset` is not used for this; see SweepPoint::skipped).
  std::uint64_t max_combinations = 0;
  // Optional live progress. The caller owns and zeroes the counter before the
  // sweep; each finished combination adds one. `progress_total` is what it
  // will reach (the active cell count) and is filled by run_sweep.
  std::atomic<std::uint64_t>* progress_done = nullptr;
  std::uint64_t progress_total = 0;
};

struct SweepPoint {
  std::uint32_t fast = 0;
  std::uint32_t slow = 0;
  Metrics metrics{};
  // Neighbourhood stability in [0, 1]: the fraction of grid-adjacent points
  // whose Sharpe is at least half this point's and whose total return has the
  // same sign. A spike surrounded by losses scores low, a plateau scores high.
  // It is a heuristic about the parameter surface, not a probability.
  double stability = 0.0;
  RunStatus status = RunStatus::ok;
  bool skipped = false;  // true when the combination was rejected before the run
  bool cancelled = false;
};

struct SweepReport {
  std::uint64_t combinations = 0;  // grid cells considered
  std::uint64_t completed = 0;     // cells actually backtested
  std::uint64_t skipped = 0;
  double wall_seconds = 0.0;
  std::uint32_t best = 0;  // index into the points span
  bool has_best = false;
  bool cancelled = false;
  std::uint64_t invariant_violations = 0;
  std::uint64_t progress_total = 0;  // mirrors SweepSpec::progress_total
};

// Run the whole grid over `dataset`. `points` must have exactly
// `SweepSpec::fast.count() * SweepSpec::slow.count()` entries; they are filled
// by grid position (row-major: slow outer, fast inner).
//
// A cancelled pool stops early: unfinished points keep their default values and
// are flagged `cancelled`, and the report says so.
[[nodiscard]] SweepReport run_sweep(const MappedDataset& dataset,
                                    ThreadPool& pool,
                                    const SweepSpec& spec,
                                    std::span<SweepPoint> points);

// Windowed form used by walk-forward: each combination is backtested over
// `range` only. Indicators are still computed over the whole dataset (the AST
// strategy does that once), so a window sees the history before it rather than
// a cold start - which is what a real walk-forward does.
[[nodiscard]] SweepReport run_sweep_range(const MappedDataset& dataset,
                                          ThreadPool& pool,
                                          const SweepSpec& spec,
                                          std::span<SweepPoint> points,
                                          RunRange range);

// Score a completed point for ranking: annualised Sharpe when the run was long
// enough to annualise, otherwise the raw total return scaled to zero mean so
// short runs cannot outrank long ones by accident. NaN/insufficient data score
// as -infinity so they never win.
[[nodiscard]] double sweep_score(const Metrics& metrics) noexcept;

// Neighbourhood stability for a row-major fast x slow grid, in place. Exposed
// so the semantics can be tested directly.
void annotate_stability(std::span<SweepPoint> points, const SweepAxis& fast,
                        const SweepAxis& slow);

struct WalkForwardSpec {
  std::uint64_t train_rows = 0;    // in-sample window length
  std::uint64_t step_rows = 0;     // advance per window (0 = train_rows)
  std::uint64_t holdout_rows = 0;  // out-of-sample length (0 = step_rows)
  SweepSpec sweep{};
};

struct WalkForwardWindow {
  std::uint64_t train_begin = 0;
  std::uint64_t train_end = 0;
  std::uint64_t test_begin = 0;
  std::uint64_t test_end = 0;
  std::uint32_t fast = 0;   // parameters chosen in sample
  std::uint32_t slow = 0;
  double in_sample_sharpe = 0.0;
  Metrics out_of_sample{};
  bool ok = false;
};

struct WalkForwardReport {
  std::vector<WalkForwardWindow> windows;
  double compounded_out_of_sample = 0.0;  // product of (1 + OOS total return)
  double mean_out_of_sample_sharpe = 0.0;
  std::uint32_t profitable_windows = 0;
  std::uint64_t combinations = 0;  // backtests run across all windows
  double wall_seconds = 0.0;
  bool cancelled = false;
};

// Rolling walk-forward. Each window optimises the sweep over
// [begin, begin+train_rows) and trades [train_end, train_end+holdout_rows).
// Returns immediately (empty report) when the dataset cannot hold one full
// train+holdout pair.
[[nodiscard]] WalkForwardReport run_walk_forward(const MappedDataset& dataset,
                                                 ThreadPool& pool,
                                                 const WalkForwardSpec& spec);

}  // namespace xylovane
