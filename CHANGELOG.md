# Changelog

All notable, user-facing changes are listed here. The project follows
[Semantic Versioning](https://semver.org/); the on-disk format has its own
version (`v1`) recorded in every dataset header.

## Unreleased

Nothing yet. Add a line here for a change that is committed but not released,
then move it under the version heading when the version is cut.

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
