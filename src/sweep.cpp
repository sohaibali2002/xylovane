// Grid sweep and walk-forward: implementation.
#include "xylovane/sweep.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

namespace xylovane {
namespace {

// One arena per worker, reused across every combination that worker runs.
// thread_local keeps it lock-free and automatically per-pool-worker; the
// allocation happens on the first combination and only grows.
struct WorkerWorkspace {
  ArenaAllocator arena{0};
  std::size_t capacity = 0;

  // Grow only when needed; a step sweep of equal windows never reallocates
  // after the first run.
  bool ensure(std::size_t bytes) {
    if (capacity >= bytes && arena.valid()) {
      arena.reset();
      return true;
    }
    ArenaAllocator fresh(bytes);
    if (!fresh.valid()) return false;
    arena = std::move(fresh);
    capacity = bytes;
    return true;
  }
};

struct SweepJob {
  const MappedDataset* dataset = nullptr;
  const SweepSpec* spec = nullptr;
  SweepPoint* points = nullptr;
  RunRange range{};
  std::atomic<std::uint64_t>* next = nullptr;
  std::atomic<std::uint64_t>* done = nullptr;
  std::atomic<std::uint64_t>* progress = nullptr;
  std::uint64_t cells = 0;
  std::uint32_t fast_cells = 0;
  std::uint64_t arena_bytes = 0;
  std::atomic<std::uint64_t>* violations = nullptr;
  std::atomic<bool>* cancelled = nullptr;
  // Shared, read-only indicator columns; nullptr means every combination
  // computes its own (the 0.3.0 behaviour).
  const IndicatorCache* cache = nullptr;
};

// One lane: pull combination indices until the grid is exhausted or the pool
// is cancelled. Everything inside the loop is indexed by position, never by
// completion order.
void sweep_lane(void* arg) noexcept {
  auto* job = static_cast<SweepJob*>(arg);
  WorkerWorkspace workspace;
  if (!workspace.ensure(static_cast<std::size_t>(job->arena_bytes))) return;

  for (;;) {
    if (job->cancelled->load(std::memory_order_relaxed)) return;
    const std::uint64_t index = job->next->fetch_add(1, std::memory_order_relaxed);
    if (index >= job->cells) return;

    const std::uint64_t fast_index = index % job->fast_cells;
    const std::uint64_t slow_index = index / job->fast_cells;
    SweepPoint& point = job->points[index];
    point.fast = job->spec->fast.value(fast_index);
    point.slow = job->spec->slow.value(slow_index);

    AstProgram program = make_ema_cross_program(
        static_cast<std::uint16_t>(point.fast),
        static_cast<std::uint16_t>(point.slow));
    if (!program.valid()) {
      point.status = RunStatus::unknown_schema;  // invalid parameter pair
      point.skipped = true;
      job->done->fetch_add(1, std::memory_order_relaxed);
      if (job->progress != nullptr) {
        job->progress->fetch_add(1, std::memory_order_relaxed);
      }
      continue;
    }

    AstStrategyConfig config = job->spec->strategy;
    config.allow_short = !job->spec->long_only;
    AstStrategy strategy(program, config);
    // Binding happens on the strategy object, before the engine calls
    // on_start, so the strategy claims the shared columns instead of
    // allocating and computing them from its own arena.
    if (job->cache != nullptr) strategy.bind_series(job->cache->source());
    const BacktestResult result = run_bars_in_arena(
        *job->dataset, strategy, job->spec->execution, workspace.arena, job->range);
    point.metrics = result.metrics;
    point.status = result.status;
    job->violations->fetch_add(result.invariant_violations,
                               std::memory_order_relaxed);
    job->done->fetch_add(1, std::memory_order_relaxed);
    if (job->progress != nullptr) {
      job->progress->fetch_add(1, std::memory_order_relaxed);
    }
  }
}

// One column of the shared indicator cache, as a pool job. The job resolves
// the price columns itself: the role lookup is a handful of comparisons, and
// keeping it inside the job leaves the job a plain, copyable struct.
struct CacheColumnJob {
  const MappedDataset* dataset = nullptr;
  RunMode mode = RunMode::bars;
  AstOp op = AstOp::ema;
  std::uint16_t period = 0;
  double* out = nullptr;
  std::size_t rows = 0;
  std::atomic<std::uint64_t>* failed = nullptr;
};

void cache_column_job(void* arg) noexcept {
  auto* job = static_cast<CacheColumnJob*>(arg);
  // Same column resolution as AstStrategy::on_start: bars put close fourth in
  // the price role, ticks put it first. A cache built with the wrong column
  // would be wrong for every combination at once, so it is resolved here and
  // never guessed.
  const std::uint32_t close_index = job->mode == RunMode::bars ? 3u : 0u;
  const std::span<const double> close =
      job->dataset->column_by_role<double>(ColumnRole::price, close_index);
  const std::span<const double> high =
      job->dataset->column_by_role<double>(ColumnRole::price, 1);
  const std::span<const double> low =
      job->dataset->column_by_role<double>(ColumnRole::price, 2);

  // Only Bollinger bands need a temporary column; every other indicator asks
  // for no scratch at all, so a tiny arena keeps the common case free of a
  // full-size allocation per column.
  const bool needs_scratch = job->op == AstOp::boll_upper ||
                             job->op == AstOp::boll_lower;
  ArenaAllocator scratch(needs_scratch ? job->rows * sizeof(double) + 4096
                                       : std::size_t{256});
  const std::span<double> out(job->out, job->rows);
  if (!scratch.valid() || close.size() != job->rows ||
      !compute_indicator_column(job->op, job->period, close, high, low, out,
                                scratch)) {
    job->failed->fetch_add(1, std::memory_order_relaxed);
  }
}

}  // namespace

void collect_indicator_keys(const AstProgram& program,
                            std::vector<IndicatorKey>& keys) {
  for (std::uint8_t i = 0; i < program.count; ++i) {
    const AstNode& node = program.nodes[i];
    if (!is_indicator(node.op)) continue;
    const IndicatorKey key{node.op, node.period};
    bool known = false;
    for (const IndicatorKey& existing : keys) {
      if (existing == key) {
        known = true;
        break;
      }
    }
    if (!known) keys.push_back(key);
  }
}

bool IndicatorCache::build(const MappedDataset& dataset, RunMode mode,
                           std::span<const IndicatorKey> keys, ThreadPool& pool) {
  columns_.clear();
  rows_ = 0;
  if (keys.empty() || dataset.rows() == 0) return false;
  const std::size_t rows = static_cast<std::size_t>(dataset.rows());

  // Allocate and validate everything before computing anything: a cache that
  // is missing one column is refused as a whole, so a caller never gets half
  // the grid from the cache and half from an arena.
  try {
    columns_.reserve(keys.size());
    for (const IndicatorKey& key : keys) {
      if (!is_indicator(key.op) || key.period == 0) {
        columns_.clear();
        return false;
      }
      bool duplicate = false;
      for (const Column& existing : columns_) {
        if (existing.key == key) {
          duplicate = true;
          break;
        }
      }
      if (duplicate) continue;
      Column column;
      column.key = key;
      column.size = rows;
      column.data = std::unique_ptr<double[], Column::Free>(
          AlignedAllocator<double>{}.allocate(rows));
      columns_.push_back(std::move(column));
    }
  } catch (...) {
    columns_.clear();
    return false;
  }
  if (columns_.empty()) return false;

  // Columns are independent, so they are built in parallel - but in batches of
  // at most one per worker. Each Bollinger column holds a full-size temporary,
  // and batching bounds that temporary memory to threads * rows * 8 bytes
  // instead of series * rows * 8.
  std::atomic<std::uint64_t> failed{0};
  const std::size_t batch = std::max<std::size_t>(1, pool.size());
  std::vector<CacheColumnJob> jobs(batch);
  for (std::size_t first = 0; first < columns_.size(); first += batch) {
    const std::size_t count = std::min(batch, columns_.size() - first);
    for (std::size_t i = 0; i < count; ++i) {
      Column& column = columns_[first + i];
      CacheColumnJob& job = jobs[i];
      job = CacheColumnJob{};
      job.dataset = &dataset;
      job.mode = mode;
      job.op = column.key.op;
      job.period = column.key.period;
      job.out = column.data.get();
      job.rows = rows;
      job.failed = &failed;
      if (!pool.submit(&cache_column_job, &job)) {
        columns_.clear();
        return false;
      }
    }
    pool.wait_idle();
    if (failed.load(std::memory_order_relaxed) != 0) {
      columns_.clear();
      return false;
    }
  }

  rows_ = rows;
  return true;
}

std::span<const double> IndicatorCache::find(AstOp op,
                                             std::uint16_t period) const noexcept {
  for (const Column& column : columns_) {
    if (column.key.op == op && column.key.period == period) return column.span();
  }
  return {};
}

std::size_t IndicatorCache::bytes() const noexcept {
  std::size_t total = 0;
  for (const Column& column : columns_) total += column.size * sizeof(double);
  return total;
}

AstSeriesSource IndicatorCache::source() const noexcept {
  AstSeriesSource handle;
  handle.context = this;
  handle.lookup = +[](const void* context, AstOp op,
                      std::uint16_t period) noexcept -> std::span<const double> {
    return static_cast<const IndicatorCache*>(context)->find(op, period);
  };
  return handle;
}

double sweep_score(const Metrics& metrics) noexcept {
  if (!metrics.valid || metrics.fills == 0) {
    return -std::numeric_limits<double>::infinity();
  }
  if (metrics.annualised) return metrics.sharpe;
  // A short run has no meaningful annualisation; rank by total return but
  // keep the scale comparable to a Sharpe so mixed runs sort sanely.
  return metrics.total_return;
}

void annotate_stability(std::span<SweepPoint> points, const SweepAxis& fast,
                        const SweepAxis& slow) {
  const std::size_t fast_cells = static_cast<std::size_t>(fast.count());
  const std::size_t slow_cells = static_cast<std::size_t>(slow.count());
  if (fast_cells == 0 || slow_cells == 0 ||
      points.size() != fast_cells * slow_cells) {
    return;
  }

  for (std::size_t s = 0; s < slow_cells; ++s) {
    for (std::size_t f = 0; f < fast_cells; ++f) {
      SweepPoint& point = points[s * fast_cells + f];
      const double score = sweep_score(point.metrics);
      point.stability = 0.0;
      if (!std::isfinite(score)) continue;

      const int sign = point.metrics.total_return >= 0.0 ? 1 : -1;
      std::uint32_t neighbours = 0;
      std::uint32_t support = 0;
      for (int ds = -1; ds <= 1; ++ds) {
        for (int df = -1; df <= 1; ++df) {
          if (ds == 0 && df == 0) continue;
          const std::ptrdiff_t ns = static_cast<std::ptrdiff_t>(s) + ds;
          const std::ptrdiff_t nf = static_cast<std::ptrdiff_t>(f) + df;
          if (ns < 0 || nf < 0 ||
              ns >= static_cast<std::ptrdiff_t>(slow_cells) ||
              nf >= static_cast<std::ptrdiff_t>(fast_cells)) {
            continue;
          }
          ++neighbours;
          const SweepPoint& other =
              points[static_cast<std::size_t>(ns) * fast_cells +
                     static_cast<std::size_t>(nf)];
          const double other_score = sweep_score(other.metrics);
          if (!std::isfinite(other_score)) continue;
          const bool same_sign = (other.metrics.total_return >= 0.0 ? 1 : -1) == sign;
          // "At least half this point's score" is the plateau test. A negative
          // score compares by magnitude, so a slightly worse neighbour counts.
          const double floor = score >= 0.0 ? score * 0.5 : score * 1.5;
          const bool comparable = score >= 0.0 ? other_score >= floor
                                               : other_score <= floor;
          if (same_sign && comparable) ++support;
        }
      }
      point.stability =
          neighbours == 0 ? 0.0
                          : static_cast<double>(support) / static_cast<double>(neighbours);
    }
  }
}

SweepReport run_sweep(const MappedDataset& dataset, ThreadPool& pool,
                      const SweepSpec& spec, std::span<SweepPoint> points) {
  return run_sweep_range(dataset, pool, spec, points, RunRange{});
}

SweepReport run_sweep_range(const MappedDataset& dataset, ThreadPool& pool,
                            const SweepSpec& spec, std::span<SweepPoint> points,
                            RunRange range, const IndicatorCache* shared) {
  SweepReport report;
  const auto started = std::chrono::steady_clock::now();

  const std::uint64_t fast_cells = spec.fast.count();
  const std::uint64_t slow_cells = spec.slow.count();
  std::uint64_t cells = fast_cells * slow_cells;
  report.combinations = cells;
  if (cells == 0 || points.size() != cells) {
    return report;
  }

  // A rejected grid (e.g. fast >= slow everywhere) is cheaper to detect up
  // front than per worker: build the first program once.
  if (!make_ema_cross_program(spec.fast.value(0), spec.slow.value(0)).valid()) {
    for (std::uint64_t i = 0; i < cells; ++i) {
      points[i].skipped = true;
      points[i].status = RunStatus::unknown_schema;
    }
    report.skipped = cells;
    return report;
  }

  const std::uint64_t cap =
      spec.max_combinations == 0 ? cells : std::min(cells, spec.max_combinations);
  const std::uint64_t active = cap;
  report.skipped = cells - active;
  // The spec is const; the report carries the total so a UI needs no second
  // call to know what the progress counter will reach.
  report.progress_total = active;

  const std::uint64_t rows = dataset.rows();
  const std::uint64_t arena_bytes =
      std::max<std::uint64_t>(execution_arena_bytes(rows, spec.execution),
                              ExecutionEngine::kMaxLatencySamples * 8u + rows * 64u);

  // The grid only ever asks for the columns its own parameter values name:
  // one EMA per fast period and one per slow period, not one pair per cell.
  // Walk-forward passes a cache it built once for the whole dataset.
  IndicatorCache cache;
  const IndicatorCache* cache_ptr = shared;
  if (cache_ptr != nullptr) {
    report.used_cache = cache_ptr->valid();
    report.cached_series = cache_ptr->series_count();
    report.cached_bytes = cache_ptr->bytes();
  } else if (spec.cache_indicators) {
    std::vector<IndicatorKey> keys;
    keys.reserve(static_cast<std::size_t>(fast_cells + slow_cells));
    for (std::uint64_t f = 0; f < fast_cells; ++f) {
      keys.push_back(IndicatorKey{AstOp::ema,
                                  static_cast<std::uint16_t>(spec.fast.value(f))});
    }
    for (std::uint64_t s = 0; s < slow_cells; ++s) {
      keys.push_back(IndicatorKey{AstOp::ema,
                                  static_cast<std::uint16_t>(spec.slow.value(s))});
    }
    const auto cache_started = std::chrono::steady_clock::now();
    if (cache.build(dataset, spec.mode, keys, pool)) {
      report.used_cache = true;
      report.cached_series = cache.series_count();
      report.cached_bytes = cache.bytes();
      report.cache_build_seconds =
          std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                        cache_started)
              .count();
    }
    // A refused cache is not an error: the grid runs exactly as it did in
    // 0.3.0, just slower, and the report says `used_cache = false`.
  }

  std::atomic<std::uint64_t> next{0};
  std::atomic<std::uint64_t> done{0};
  std::atomic<std::uint64_t> violations{0};
  std::atomic<bool> cancelled{false};

  SweepJob job;
  job.dataset = &dataset;
  job.spec = &spec;
  job.points = points.data();
  job.next = &next;
  job.done = &done;
  job.cells = active;
  job.fast_cells = static_cast<std::uint32_t>(fast_cells);
  job.arena_bytes = arena_bytes;
  job.violations = &violations;
  job.cancelled = &cancelled;
  job.progress = spec.progress_done;
  job.range = range;
  job.cache = report.used_cache ? cache_ptr : nullptr;

  // One lane per worker. Fewer lanes than combos would still be correct, but
  // this is the shape that lets the pool steal.
  const std::uint32_t lanes = pool.size();
  for (std::uint32_t lane = 0; lane < lanes; ++lane) {
    if (!pool.submit(&sweep_lane, &job)) {
      cancelled.store(true, std::memory_order_relaxed);
      break;
    }
  }
  pool.wait_idle();

  report.cancelled = pool.cancel_requested() || cancelled.load(std::memory_order_relaxed);
  report.completed = std::min(done.load(std::memory_order_relaxed), active);
  report.invariant_violations = violations.load(std::memory_order_relaxed);

  // Unfinished cells (cancelled sweep) are flagged so a caller never mistakes
  // a default-initialised point for a real result.
  if (report.completed < active) {
    for (std::uint64_t i = report.completed; i < active; ++i) {
      points[static_cast<std::size_t>(i)].cancelled = true;
    }
  }

  annotate_stability(points, spec.fast, spec.slow);

  // Rank. Ties keep the earlier grid cell, which keeps the choice stable.
  double best_score = -std::numeric_limits<double>::infinity();
  for (std::uint64_t i = 0; i < active; ++i) {
    const SweepPoint& point = points[static_cast<std::size_t>(i)];
    if (point.skipped || point.cancelled || point.status != RunStatus::ok) continue;
    const double score = sweep_score(point.metrics);
    if (score > best_score) {
      best_score = score;
      report.best = static_cast<std::uint32_t>(i);
      report.has_best = true;
    }
  }

  const auto finished = std::chrono::steady_clock::now();
  report.wall_seconds = std::chrono::duration<double>(finished - started).count();
  return report;
}

WalkForwardReport run_walk_forward(const MappedDataset& dataset, ThreadPool& pool,
                                    const WalkForwardSpec& spec) {
  WalkForwardReport report;
  const auto started = std::chrono::steady_clock::now();

  const std::uint64_t rows = dataset.rows();
  const std::uint64_t train = spec.train_rows;
  const std::uint64_t step = spec.step_rows == 0 ? train : spec.step_rows;
  const std::uint64_t holdout = spec.holdout_rows == 0 ? step : spec.holdout_rows;
  if (train == 0 || holdout == 0 || rows < train + holdout) return report;

  const std::uint64_t cells = spec.sweep.fast.count() * spec.sweep.slow.count();
  if (cells == 0) return report;

  // One buffer for every window's grid, reused: the peak grid is the only
  // allocation in the walk-forward.
  std::vector<SweepPoint> points(static_cast<std::size_t>(cells));

  // One cache for the whole walk-forward: every window sweeps the same grid of
  // periods over the same dataset, so the columns are computed once instead of
  // once per window per combination. The out-of-sample runs bind the same
  // columns, which also keeps them bit-identical to the in-sample ones.
  IndicatorCache cache;
  const IndicatorCache* cache_ptr = nullptr;
  if (spec.sweep.cache_indicators) {
    std::vector<IndicatorKey> keys;
    keys.reserve(static_cast<std::size_t>(spec.sweep.fast.count() +
                                          spec.sweep.slow.count()));
    for (std::uint64_t f = 0; f < spec.sweep.fast.count(); ++f) {
      keys.push_back(IndicatorKey{AstOp::ema, static_cast<std::uint16_t>(
                                                  spec.sweep.fast.value(f))});
    }
    for (std::uint64_t s = 0; s < spec.sweep.slow.count(); ++s) {
      keys.push_back(IndicatorKey{AstOp::ema, static_cast<std::uint16_t>(
                                                  spec.sweep.slow.value(s))});
    }
    // A refused cache means every window computes its own columns, which is
    // what walk-forward did before; no result depends on it, so the false is
    // simply handled by leaving cache_ptr null.
    if (cache.build(dataset, spec.sweep.mode, keys, pool)) {
      cache_ptr = &cache;
    }
  }

  double compounded = 1.0;
  double sharpe_sum = 0.0;
  std::uint32_t evaluated = 0;

  for (std::uint64_t begin = 0; begin + train + holdout <= rows; begin += step) {
    if (pool.cancel_requested()) {
      report.cancelled = true;
      break;
    }
    const std::uint64_t train_end = begin + train;
    const std::uint64_t test_end = std::min(train_end + holdout, rows);

    // In-sample optimisation over the training window only.
    std::fill(points.begin(), points.end(), SweepPoint{});
    const SweepReport sweep = run_sweep_range(dataset, pool, spec.sweep, points,
                                              RunRange{begin, train_end},
                                              cache_ptr);
    report.combinations += sweep.completed;
    if (!sweep.has_best) {
      // Still record the window: a window with no tradeable point is a result
      // (usually "not enough rows for any warm-up"), not a silent gap.
      WalkForwardWindow empty;
      empty.train_begin = begin;
      empty.train_end = train_end;
      empty.test_begin = train_end;
      empty.test_end = test_end;
      report.windows.push_back(empty);
      continue;
    }

    const SweepPoint& best = points[sweep.best];
    WalkForwardWindow window;
    window.train_begin = begin;
    window.train_end = train_end;
    window.test_begin = train_end;
    window.test_end = test_end;
    window.fast = best.fast;
    window.slow = best.slow;
    window.in_sample_sharpe = best.metrics.sharpe;

    AstProgram program = make_ema_cross_program(
        static_cast<std::uint16_t>(window.fast),
        static_cast<std::uint16_t>(window.slow));
    AstStrategyConfig config = spec.sweep.strategy;
    config.allow_short = !spec.sweep.long_only;
    AstStrategy strategy(program, config);
    if (cache_ptr != nullptr) strategy.bind_series(cache_ptr->source());
    const BacktestResult out = run_bars(dataset, strategy, spec.sweep.execution,
                                       RunRange{train_end, test_end});
    report.combinations += 1;
    window.out_of_sample = out.metrics;
    window.ok = out.status == RunStatus::ok;
    if (window.ok && out.metrics.valid) {
      compounded *= 1.0 + out.metrics.total_return;
      sharpe_sum += out.metrics.sharpe;
      ++evaluated;
      if (out.metrics.total_return > 0.0) ++report.profitable_windows;
    }
    report.windows.push_back(window);
  }

  report.compounded_out_of_sample = compounded - 1.0;
  report.mean_out_of_sample_sharpe =
      evaluated == 0 ? 0.0 : sharpe_sum / static_cast<double>(evaluated);
  const auto finished = std::chrono::steady_clock::now();
  report.wall_seconds = std::chrono::duration<double>(finished - started).count();
  return report;
}

}  // namespace xylovane
