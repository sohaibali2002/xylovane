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
#include <memory>
#include <span>
#include <vector>

#include "xylovane/aligned.hpp"
#include "xylovane/engine.hpp"
#include "xylovane/strategy_ast.hpp"
#include "xylovane/thread_pool.hpp"
#include "xylovane/validation.hpp"

namespace xylovane {

// ------------------------------------------------- shared indicator cache --

// Identity of one indicator column: what the strategy would have computed.
struct IndicatorKey {
  AstOp op = AstOp::ema;
  std::uint16_t period = 0;

  friend bool operator==(const IndicatorKey& a, const IndicatorKey& b) noexcept {
    return a.op == b.op && a.period == b.period;
  }
};

// Append every indicator node of `program` to `keys`, keeping the first
// occurrence order and skipping duplicates already in `keys`.
void collect_indicator_keys(const AstProgram& program,
                            std::vector<IndicatorKey>& keys);

// Every indicator column a grid needs, computed once per dataset, in parallel,
// and read by every combination through AstStrategy::bind_series.
//
// Why this exists: a 10 x 7 EMA grid over 200k bars used to run 70 strategies
// that each allocated and computed two 1.6 MB EMA columns - 140 full passes
// over the close column. The grid only ever asks for 17 distinct columns, so
// the cache computes those 17 and each combination binds two pointers.
//
// What it is not: a shortcut in the results. Cached and uncached columns come
// from the same function (compute_indicator_column), so a sweep produces
// bit-identical numbers either way; tests/test_sweep.cpp holds that line.
//
// Memory: series_count() * rows * 8 bytes, owned by the cache, 64-byte aligned,
// and never touched by a run arena, so a worker can reset its arena per
// combination without invalidating anything.
class IndicatorCache {
 public:
  IndicatorCache() = default;
  IndicatorCache(const IndicatorCache&) = delete;
  IndicatorCache& operator=(const IndicatorCache&) = delete;
  IndicatorCache(IndicatorCache&&) noexcept = default;
  IndicatorCache& operator=(IndicatorCache&&) noexcept = default;
  ~IndicatorCache() = default;

  // Compute every key over `dataset`. Returns false (and leaves the cache
  // empty) when a column cannot be built - an ATR on ticks, a key that is not
  // an indicator, or an allocation failure - so the caller can fall back to
  // per-run computation instead of reporting wrong numbers.
  [[nodiscard]] bool build(const MappedDataset& dataset, RunMode mode,
                           std::span<const IndicatorKey> keys, ThreadPool& pool);

  [[nodiscard]] std::span<const double> find(AstOp op,
                                             std::uint16_t period) const noexcept;
  [[nodiscard]] std::size_t series_count() const noexcept { return columns_.size(); }
  [[nodiscard]] std::size_t rows() const noexcept { return rows_; }
  [[nodiscard]] std::size_t bytes() const noexcept;
  [[nodiscard]] bool valid() const noexcept { return rows_ != 0 && !columns_.empty(); }

  // Handle for AstStrategy::bind_series. Valid while this cache is alive.
  [[nodiscard]] AstSeriesSource source() const noexcept;

 private:
  // A column is raw, 64-byte-aligned storage that is written exactly once by
  // the worker that computes it. It is deliberately not zero-filled: the
  // indicator pass overwrites every element, and on a 10 million row dataset
  // the memset alone cost more than the EMA it preceded.
  struct Column {
    IndicatorKey key{};

    struct Free {
      void operator()(double* ptr) const noexcept {
        AlignedAllocator<double>{}.deallocate(ptr, 0);
      }
    };

    std::unique_ptr<double[], Free> data;
    std::size_t size = 0;

    [[nodiscard]] std::span<const double> span() const noexcept {
      return std::span<const double>(data.get(), size);
    }
  };

  std::vector<Column> columns_;
  std::size_t rows_ = 0;
};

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
  // Compute each distinct indicator column once and share it across the grid
  // (see IndicatorCache). Off by default because it was measured, not assumed:
  // on a 200k-bar dataset with 696 EMA-cross combinations the shared cache ran
  // 2-3% slower than recomputing per combination. Indicators are cheap next to
  // the event loop, a lane's own columns stay in L2 while a shared cache has to
  // be re-read from memory, and the two effects roughly cancel. It is a pure
  // correctness-neutral switch (the tests pin both paths to the same bits), and
  // it should win where a strategy carries many indicator nodes; enable it with
  // --indicator-cache or set this field.
  bool cache_indicators = false;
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
  // Shared indicator cache: whether this run used one, how many columns it
  // held, how much memory that took and how long building it cost. When
  // `used_cache` is false the sweep computed indicators per combination, which
  // is slower but gives the same numbers.
  bool used_cache = false;
  std::uint64_t cached_series = 0;
  std::uint64_t cached_bytes = 0;
  double cache_build_seconds = 0.0;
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
// `shared` lets walk-forward build the indicator cache once and hand the same
// columns to every window; pass nullptr to let this call build its own.
[[nodiscard]] SweepReport run_sweep_range(const MappedDataset& dataset,
                                          ThreadPool& pool,
                                          const SweepSpec& spec,
                                          std::span<SweepPoint> points,
                                          RunRange range,
                                          const IndicatorCache* shared = nullptr);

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
