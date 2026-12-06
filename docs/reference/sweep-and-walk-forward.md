# Sweeps and walk-forward (`sweep.hpp`)

Two tools for answering "is this strategy any good?" with more than one path
through the data. Both run on the thread pool and both refuse to overstate:
a grid's best point is reported with its stability and, through
[`validation.hpp`](validation.md), a deflated Sharpe ratio.

## Grid sweep

```cpp
xylovane::SweepSpec spec;
spec.fast = {4, 20, 4};    // 4, 8, 12, 16, 20
spec.slow = {24, 60, 6};   // 24, 30, ..., 60
spec.mode = xylovane::RunMode::bars;
spec.long_only = false;

std::vector<xylovane::SweepPoint> points(spec.fast.count() * spec.slow.count());
xylovane::SweepReport report =
    xylovane::run_sweep(dataset, xylovane::shared_pool(), spec, points);
```

`points` is row-major: slow outer, fast inner. Every cell is independent, so
results are indexed by grid position and never by completion order — a 1-thread
and a 16-thread run produce identical arrays.

| Field | Meaning |
|---|---|
| `SweepPoint::metrics` | The full `Metrics` of that combination. |
| `SweepPoint::stability` | Fraction of the 8 grid neighbours whose score is at least half this point's (same sign). A spike surrounded by losses scores low; a plateau scores high. A heuristic about the surface, not a probability. |
| `SweepPoint::skipped` / `cancelled` | The point was never run (invalid parameters, grid cap) or the sweep stopped first. Never present either as a result. |
| `SweepReport::best` / `has_best` | Index of the highest `sweep_score` among completed, ok points. Ties keep the earlier cell. |
| `SweepReport::invariant_violations` | Sum over all runs; any non-zero value is an engine bug, not a market result. |

`sweep_score` ranks by annualised Sharpe when the run was long enough to
annualise, otherwise by total return, and returns negative infinity for runs that
never filled, so an empty run can never win.

### Progress and cancellation

`SweepSpec::progress_done` is an optional `std::atomic<uint64_t>*` the caller
zeroes; each finished combination adds one. `progress_total` in the report is
what it will reach. `ThreadPool::request_cancel()` stops the lanes and every
unfinished cell is flagged `cancelled`.

### Cost model

- One arena per worker, reused for every combination that worker runs. A
  thousand-run sweep allocates once per worker, not once per run.
- One lane job per worker, pulling from an atomic cursor, so a slow combination
  cannot strand a lane.
- Indicator columns are computed per strategy start, over the whole dataset.
  That is the dominant cost of a short-window sweep; it is not cached across
  combinations.

## Walk-forward

```cpp
xylovane::WalkForwardSpec spec;
spec.train_rows = 40000;    // optimise here
spec.holdout_rows = 20000;  // trade here
spec.step_rows = 20000;     // advance 20000 rows per window (0 = train_rows)
spec.sweep = sweep_spec;
auto report = xylovane::run_walk_forward(dataset, pool, spec);
```

Each window runs the whole grid over `[begin, begin+train_rows)`, takes the best
point by `sweep_score`, then runs those parameters once over
`[train_end, train_end+holdout_rows)`. The in-sample numbers are discarded; only
the out-of-sample runs feed the summary.

| Field | Meaning |
|---|---|
| `windows[i].fast/slow` | Parameters chosen in sample for that window. |
| `windows[i].in_sample_sharpe` | What the winning point looked like *before* it was chosen — a selection-biased number. |
| `windows[i].out_of_sample` | The honest half: metrics of the parameter pair after the fact. |
| `compounded_out_of_sample` | Product of `(1 + total_return)` over valid windows. |
| `profitable_windows` | Windows with a positive out-of-sample return. |

A window with no tradeable point is still recorded, with `ok == false`, so a gap
is visible rather than silently skipped. A dataset shorter than one
train+holdout pair returns an empty report.

## Shared indicator cache

A grid of `fast x slow` EMA pairs only ever uses `fast + slow` distinct EMA
columns, but without a cache every combination allocates and computes its own
two. `IndicatorCache` (`sweep.hpp`) computes each distinct `(op, period)` column
once, in batches of one job per worker so that Bollinger temporaries do not
multiply with the number of columns, into 64-byte-aligned storage that is never
zero-filled. `AstStrategy::bind_series` then hands the columns over, and a
combination's `on_start` binds `const double*` instead of allocating.

Cached and uncached runs come from the same function
(`compute_indicator_column`), and `tests/test_sweep.cpp` pins them byte-for-byte:
`cached.metrics == plain.metrics` for every cell of a 16-cell grid.

**It is not faster here, and it says so.** Measured on 200,000 synthetic bars,
a 16 x 44-period grid (696 combinations) at 4 threads:

```
indicators : 53 shared columns (80.9 MB, built in 0.048 s)
cache A/B  : shared 1.340 s, per-combination 1.299 s, speedup 0.97x
cache A/B  : results bit-identical
```

The reason is arithmetic, not tuning: an EMA pass over 200,000 bars is a few
percent of the event loop that follows it, a lane's own two columns stay in L2
because they are written and read in the same run, and the shared cache forces
those reads out to memory instead. `SweepSpec::cache_indicators` therefore
defaults to `false`, `--indicator-cache` turns it on, and `--compare-cache`
re-measures it. On Apple Silicon the balance may differ; that has not been
measured.

## What these numbers do not say

A sweep on one dataset is a search, and its best result is the maximum of N
noisy estimates. The CLI prints the deflated Sharpe against the number of
combinations for that reason. Walk-forward reduces, but does not remove, the
problem: the windows overlap in market regime, the model is synthetic, and a
negative compounded return is a perfectly ordinary outcome — the example in the
CLI reference is negative.

## Reference output

From `xylovane_cli walk-forward /tmp/xy_final.xylovane --train 40000 --holdout
20000 --fast 4:12:4 --slow 24:48:8` on 200,000 synthetic bars (Linux x86_64):

```
windows    : 4, 52 backtests in 0.11 s

  train                test                 fast slow  in-sharpe  oos-return %  oos-dd %
  [     0,  40000)  [ 40000,  60000)     4   40      0.991       -5.532     5.946
  [ 40000,  80000)  [ 80000, 100000)     4   24     -2.162       +4.150     6.074
  [ 80000, 120000)  [120000, 140000)     4   32      3.640       -8.169     9.141
  [120000, 160000)  [160000, 180000)    12   24     -2.902       +1.257     5.646

out-of-sample: compounded -8.513 %, mean sharpe -1.694, 2/4 profitable windows
note         : this is one path through one synthetic market model; it is not evidence of an edge
```
