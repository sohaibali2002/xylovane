# Changelog

All notable, user-facing changes are listed here. The project follows
[Semantic Versioning](https://semver.org/); the on-disk format has its own
version (`v1`) recorded in every dataset header.

## Unreleased

Nothing yet. Add a line here for a change that is committed but not released,
then move it under the version heading when the version is cut.

## 0.4.0 — 2026-12-06

Swift 6 package, SwiftUI/Metal app, and the sweep indicator cache the 0.3.0
changelog listed as missing. The on-disk format is unchanged (`v1`).

### Added

- **Shared indicator cache for sweeps** (`IndicatorCache` in `sweep.hpp` /
  `sweep.cpp`): each distinct `(operator, period)` column a grid needs is
  computed once on the pool, in batches of one per worker, into 64-byte-aligned
  storage that is never zero-filled; combinations bind those spans read-only via
  `AstStrategy::bind_series(AstSeriesSource)`. `compute_indicator_column` is now
  the single implementation used by both a strategy's `on_start` and the cache,
  so cached and uncached columns cannot drift apart. Walk-forward builds one
  cache for all windows. `SweepSpec::cache_indicators` and
  `--indicator-cache` / `--compare-cache` control it.
- **`ast_run` on the bridge**: `AstProgramView` (a flat 64-node program with its
  four rule slots), `AstRunConfig`, `ast_program_valid`, `ast_series_limit`,
  `ast_node_limit`, `ast_no_node`, `ast_operator_arity`, plus
  `sweep_used_indicator_cache` / `sweep_cached_series` / `sweep_cached_bytes`.
  The `AstOperator` mirror is static_assert-checked against the engine enum.
- **`Package.swift`** (Swift tools 6.0, macOS 14, iOS 17): `CXylovaneBridge`
  compiles the engine's own sources as a C++ target; `XylovaneKit` is the Swift
  wrapper; `XylovaneApp` is added only on macOS. Package-level C++20 is set for
  the clang importer, with `-std=c++23` for the target.
- **`XylovaneKit`**: datasets (open, generate, zero-copy column views),
  `StrategyProgram` builder with the engine's rails (64 nodes, 12 indicator
  columns, backwards-only operands), `run`/`validate`, `EquityCurve` as
  `UnsafeBufferPointer` views, sweeps with `AsyncStream` progress,
  `SweepOutcome` and a normalised heatmap value per cell.
- **`scripts/build_xcframework.sh`**: macos-arm64 + ios-arm64 static slices
  folded with `xcodebuild -create-xcframework`; refuses to run off macOS.
- **`app/XylovaneApp`**: SwiftUI (macOS 14 / iOS 17) with four screens - dataset
  quick launch, condition builder with debounced runs, results, sweep dashboard
  with a Canvas heatmap and stability/DSR badges - and a Metal chart that
  decimates the curve to per-pixel min/max in a compute kernel and draws at
  120 Hz. XcodeGen spec in `app/XylovaneApp/project.yml`.
- **Documentation**: `how-to/apple-silicon-app.md`, and updates to the README,
  CLI, bridge, sweep and Swift how-to pages.

### Changed

- The Swift module is `CXylovaneBridge` (was `XylovaneBridge`), and its module
  map moved to `include/module.modulemap`, where SwiftPM looks for it. Swift
  code writes `import CXylovaneBridge` and reaches the C++ declarations through
  their `xylovane_bridge` namespace.
- `bridge_version()` reports 0.4.0; `PROJECT_VERSION` is 0.4.0.
- `xylovane_cli sweep` accepts its switches in the last argument position; the
  whole-value guard used to reject a trailing `--long-only`.

### Verified

- Linux x86_64, GCC 13: Release + LTO build clean; **35,668 checks in 100 cases,
  0 failed**, under `-DXYLOVANE_WARNINGS_AS_ERRORS=ON` and with ASan + UBSan.
  New coverage: cache columns byte-equal to direct computation, cached vs
  uncached sweeps bit-identical, bound strategy trades identically, key
  deduplication, and the first bridge tests (open, generate, `ast_run` matching
  the engine's EMA-cross run, forward-reference refusal, operator arity, sweep
  cache reporting).
- Swift 6.0.3 on Linux x86_64: `swift build` of `CXylovaneBridge` and
  `XylovaneKit` clean, `swift test` **11 tests, 0 failures** - dataset round
  trip, program rails, deterministic runs, zero-copy curve, validation, sweep
  with and without the shared cache, progress stream.
- Cache A/B on 200,000 bars, 696 combinations, 4 threads: shared 1.34 s,
  per-combination 1.30 s, results bit-identical. The cache is therefore **not**
  a speed-up on this workload and is off by default (see limitations).

### Known limitations

- The cache loses about 2-3 % on EMA-cross grids: indicators are cheap next to
  the event loop, and a lane's own columns stay in L2 while shared columns are
  re-read from memory. It is kept for measurement and for strategies with many
  indicator nodes, not advertised as faster.
- `Package.swift` uses `-std=c++23` as an unsafe flag, so the package is usable
  locally or through the xcframework, not as a remote SwiftPM dependency.
- The SwiftUI/Metal app has never been built: there is no macOS or Xcode in this
  environment, and on Linux only `swiftc -parse` runs over its sources. Only the
  kit and the C++ it calls are covered by tests.
- `scripts/build_xcframework.sh` and `app/XylovaneApp/project.yml` are unrun for
  the same reason; both say so in their own comments.
- Metal on iOS has no 64-bit floats, so the chart converts the curve to Float
  once per run, and the y axis fits the whole curve rather than the visible
  window.
- Apple Silicon performance is still unmeasured: there is no Apple hardware
  here, so no `-mcpu=native` numbers exist.

## 0.3.0 — 2026-12-06

Parallelism, parameter search and statistics. The on-disk format is unchanged
(`v1`): every dataset from 0.1.0 and 0.2.0 still opens.

### Added

- **Work-stealing thread pool** (`thread_pool.hpp`, `thread_pool.cpp`): one
  lock-free bounded ring per worker (Vyukov MPMC), owner drains its own ring
  first and steals from the others, futex parking after a bounded spin, exact
  completion counting so `wait_idle()` cannot return early, and cancellation
  that drains queued work instead of hanging. `shared_pool()` is process-wide;
  `pool_for(n)` caches a smaller pool so `--threads 2` means two workers.
- **Generation on the pool**: `src/synthetic.cpp` no longer creates and joins
  `std::thread`s per call; chunks are submitted to the pool and the result stays
  deterministic for every thread count (chunk-seeded RNG unchanged).
- **Strategy AST** (`strategy_ast.hpp`, `strategy_ast.cpp`): a flat 64-node
  expression program with four rule slots, evaluated in one forward pass.
  Operators cover price leaves, six indicator series, arithmetic, comparisons,
  cross-above/cross-below and logic. NaN operands make every comparison false,
  so warm-up cannot fire a rule. Builders: `make_ema_cross_program`,
  `make_rsi_program`. A strategy that cannot start reports
  `RunStatus::unknown_schema` rather than trading nothing.
- **Grid sweep** (`sweep.hpp`, `sweep.cpp`): two-axis fast/slow EMA search over
  the pool, one lane per worker pulling from an atomic cursor, one reused arena
  per worker, live progress counter, cancellation, neighbourhood stability and a
  deterministic ranking (`sweep_score`).
- **Walk-forward**: rolling in-sample optimisation followed by an out-of-sample
  run per window; windows with no tradeable point are recorded with `ok=false`
  rather than skipped silently.
- **Validation** (`validation.hpp`, `validation.cpp`): normal CDF/quantile,
  sample skewness and kurtosis, per-sample Sharpe, deflated Sharpe ratio (the
  single-trial case is handled explicitly instead of dividing by a 0-quantile),
  circular block bootstrap of maximum drawdown and terminal return, drawdown
  helpers. Reproducible from the seed; no allocation beyond caller scratch.
- **Windowed and arena-reusing runs** (`engine.hpp`): `RunRange`,
  `run_bars_in_arena`, `run_ticks_in_arena`, `execution_arena_bytes`, and
  `BacktestResult::equity_curve` / `equity_timestamps` published only when the
  arena outlives the call.
- **CLI**: `sweep` and `walk-forward` subcommands, both printing the deflated
  Sharpe next to the Sharpe and the bootstrap percentiles next to the observed
  drawdown.
- **Bridge**: `backtest_run`, `backtest_validate`, async `sweep_start` /
  `sweep_cancel` / `sweep_state` / `sweep_done` / `sweep_total` /
  `sweep_fraction`, `sweep_entry_at`, `sweep_best_index`,
  `sweep_best_equity_curve`, all POD or raw pointers.
- **Documentation**: `reference/thread-pool.md`, `reference/strategy-ast.md`,
  `reference/sweep-and-walk-forward.md`, `reference/validation.md`, plus CLI,
  C++ API and bridge reference updates.
- **Verification suite**: 90 cases / 35,276 checks, adding pool correctness and
  cancellation, AST node semantics, sweep coverage/determinism/cancellation,
  walk-forward windows, and the validation helpers and bootstrap.

### Fixed

- A windowed run sized its arena by the window length while the strategy
  allocates indicator columns for every dataset row; the arena was exhausted,
  `on_start` returned, and the run reported `ok` with no fills. The arena is now
  budgeted by dataset rows, and a strategy that is not ready after `on_start`
  reports `unknown_schema`.

### Changed

- `bridge_version()` now reports 0.3.0 from `PROJECT_VERSION`; no hard-coded
  version string remains.
- Generation keeps its thread-count semantics but no longer pays thread
  creation per call.

### Verified

- Linux x86_64, GCC 13, CMake 4.5.1, Release with LTO: build clean, 90 cases /
  35,276 checks pass; the same suite passes with
  `-DXYLOVANE_WARNINGS_AS_ERRORS=ON` and with `-DXYLOVANE_ENABLE_SANITIZERS=ON`
  (ASan + UBSan, zero reports).
- `sweep` on 200,000 generated bars: 35 combinations in 0.05 s, `0 violations`,
  DSR 0.016 against 35 trials, bootstrap percentiles printed.
- `walk-forward` on the same dataset: 4 windows, 52 backtests, compounded
  out-of-sample -8.513 %, 2/4 profitable windows.

### Known limitations

- Walk-forward compounds the out-of-sample returns of windows that overlap in
  regime; it reduces selection bias, it does not remove it, and one synthetic
  path is not evidence of an edge.
- Stability is a neighbourhood heuristic on the grid, not a probability.
- The bootstrap preserves block-length dependence of the sample, not the market
  process that produced it.
- Indicator columns are rebuilt per sweep combination; a cached warm-up would
  speed short-window sweeps but is not implemented.
- Apple Silicon is still compile-guarded and unmeasured; the pool sets no QoS.
- The bridge's sweep/backtest surface compiles but has no automated test in this
  repository; only the CLI paths are exercised.
- No licence file.

## 0.2.0 — 2026-12-06

The engine core: from "a store of market data" to "a backtest you can run".
The on-disk format is unchanged (`v1`); datasets written by 0.1.0 still open.

### Added

- **Memory primitives** (`include/xylovane/memory.hpp`): a caller-owned bump
  arena for run-time state (aligned to 64 bytes, one allocation per run) and a
  lock-free single-producer/single-consumer ring for the order queue, both
  with power-of-two sizing checked at construction.
- **Indicator kernels** (`include/xylovane/indicators.hpp`,
  `src/indicators.cpp`): SMA, EMA, rolling standard deviation, Bollinger bands,
  RSI and ATR over contiguous columns. Warm-up produces NaN rather than a
  fabricated value; every kernel has a scalar reference and a NEON /
  Accelerate path chosen at build time.
- **Execution engine** (`include/xylovane/engine.hpp`,
  `include/xylovane/order_book.hpp`, `src/engine.cpp`): market, limit, IOC, FOK
  and stop orders, partial fills against an L1 book, two-clock latency
  (feed + order, optional seeded jitter), maker/taker fees and slippage,
  per-order lifecycle (submitted / filled / partially filled / rejected /
  cancelled), and an invariant log that flags any fill that broke an engine
  rule.
- **Portfolio ledger** (`include/xylovane/portfolio.hpp`,
  `src/portfolio.cpp`): average-cost accounting, realized and unrealized P&L,
  cash and equity curve, drawdown series, and metrics — CAGR, volatility,
  Sharpe, Sortino, Calmar, win rate, profit factor. Runs shorter than a year
  report `n/a` rather than annualising noise.
- **CRTP strategy interface** (`include/xylovane/strategies.hpp`) with two
  demonstration strategies, `ema_cross` (bars) and `mean_reversion` (ticks), and
  a CLI that refuses a strategy that does not match the dataset kind.
- **`xylovane_cli backtest`**: runs a dataset through the engine and prints
  throughput, order lifecycle counts, partial fills, latency percentiles, the
  equity/ledger identity, risk metrics, drawdown, trade statistics and the
  invariant count; flags for latency, jitter, slippage, fees, starting cash and
  seed.
- **Bridge support** for the new layer: dataset discovery for the app plus the
  version string now tracks the project version.
- **Documentation**: `docs/reference/engine-api.md`, `indicators.md`,
  `portfolio-and-metrics.md`, `docs/how-to/backtest.md`,
  `docs/how-to/write-a-strategy.md`, `docs/explanation/execution-model.md`,
  and updates to the CLI and C++ API references.
- **Verification suite** grew to 61 cases / 27,052 checks, adding indicator
  agreement with scalar references, arena and ring-buffer behaviour, matching,
  latency and invariant coverage, and the portfolio accounting identity.

### Changed

- `xylovane` now contains indicators, the engine and the portfolio, so linking
  it is enough for a headless run; the CLI and bridge link the same archive.

### Fixed

- An aligned `new[]` / `delete[]` mismatch in the arena, found by the
  sanitizer build.

### Verified

- Linux x86_64, GCC 13, CMake 4.5.1, Release with LTO: build clean, 61 cases /
  27,052 checks pass; also clean with `-Werror` and with ASan + UBSan.
- `backtest` on a generated 200,000-bar dataset runs at the reported
  throughput with `0 violations`; tick datasets run through
  `mean_reversion` with partial fills and invariant checks.

### Known limitations

- The market model is simple: an L1 book with thin synthetic depth and no queue
  position, no self-impact, no multi-venue routing. Fill counts and partials on
  synthetic data say nothing about a real venue.
- Latency is event-clock time quantised by the data: with 60 s bars every fill
  waits for the next bar, so a latency of 20 µs still reports p50 near 60 s.
- The two strategies are interface demonstrations with no edge; their P&L is
  synthetic noise.
- No Apple Silicon build or measurement yet; Accelerate, NEON and ARM CRC32 are
  compile-guarded and unexercised here.
- No Swift package, Xcode project or Metal renderer, and no thread pool.
- No licence file.

## 0.1.0 — 2026-12-06

First commit. The framework is named **Xylovane**; nothing has been released
before this, so this entry describes the starting state rather than a diff.

### Added

- **Columnar dataset store** (`include/xylovane/`, `src/data_store.cpp`):
  128-byte header, 64-byte column descriptors, 64-byte-aligned columns, mapped
  read-only on open and validated before any column is exposed. Format version
  `1`, magic `XYLOVANE`, little-endian with an endian tag.
- **Atomic writer**: temp file in the destination directory, `msync`, `rename`.
  An interrupted write leaves the previous dataset intact.
- **CRC32C** (`src/crc32c.cpp`): ARMv8 CRC extension, x86 SSE4.2, and a
  software slicer fallback. Header, column table and per-column payload CRCs.
- **Synthetic market generator** (`src/synthetic.cpp`): GBM bars with an
  Ornstein–Uhlenbeck volatility process, and mean-reverting tick streams.
  Chunk-seeded, so output is independent of thread count.
- **CLI judge** (`xylovane_cli`): `gen`, `info`, `scan`, `bench`.
- **Swift interop library** (`xylovane_bridge`): narrow C++ surface for Swift 6
  C++ interop, blocking generation, pollable progress counters.
- **Verification suite**: 23 cases / 12,507 checks — layout arithmetic, CRC
  vectors, writer atomicity, open-time validation, mapping and column access,
  generator determinism, market invariants.
- **Documentation**: `README.md`, tutorial, how-to guides, reference pages for
  the CLI, C++ API, file format and bridge, plus architecture notes.

### Verified

- Linux x86_64, GCC 13, CMake 4.5.1, Release with LTO: build clean, all tests
  pass; also clean with `-Werror` and with ASan + UBSan.
- Benchmark on the same host (4 threads, synthetic data in page cache):
  2 M bars generated at 4.68 M rows/s, 20 M ticks at 12.52 M events/s; scans at
  roughly 5 GB/s.

### Known limitations

- No strategy, indicator, portfolio, matching or accounting code yet.
- No Apple Silicon build or measurement has been performed; the arm64 paths
  (Accelerate, NEON, ARM CRC32, `-mcpu=native`) are compile-guarded only.
- No Swift package, Xcode project or Metal renderer.
- No thread pool: generation creates threads per call.
- No licence file.
