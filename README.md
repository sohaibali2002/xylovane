# Xylovane

Xylovane is a C++23 engine for quantitative backtesting, written for Apple
Silicon (arm64 macOS) and built to be driven by a SwiftUI / Metal desktop front
end through a C++ interoperability boundary.

**Status: 0.4.0 — Swift package and app.** On top of the 0.3.0 engine there is a
Swift 6 package (`Package.swift`), an idiomatic `XylovaneKit` wrapper, a shared
sweep indicator cache, and a multiplatform SwiftUI app with a 120 Hz Metal
chart (`app/XylovaneApp`). The app has not been built in Xcode here, and there
is still no Apple Silicon measurement; the market model is deliberately simple —
see
[docs/explanation/execution-model.md](docs/explanation/execution-model.md) for
what is and is not simulated. A grid's best Sharpe on this data is not evidence
of an edge, and the CLI prints the deflated figure next to it for that reason.

## What works today

- **Memory-mapped columnar store.** A dataset is one file: a 128-byte header, a
  table of 64-byte column descriptors, then 64-byte-aligned contiguous columns.
  Readers map the file read-only and hand out spans into the mapping — no
  parsing, no copying, no per-record allocation.
- **Integrity on open.** CRC32C over the header, the column table and (when
  written) every column; hardware CRC on ARMv8 and x86 SSE4.2, software
  slicing-by-8 otherwise.
- **Atomic writes.** A writer fills a temp file in the target directory,
  `msync`s it, then `rename`s it into place. A crashed write leaves the
  previous dataset untouched.
- **Deterministic synthetic data.** Geometric Brownian motion bars with an
  Ornstein–Uhlenbeck volatility process, and a Poisson-arrival tick stream,
  generated in parallel straight into the mapping. Same seed, same bytes.
- **Indicator kernels.** SMA, EMA, rolling standard deviation, Bollinger bands,
  RSI and ATR over contiguous columns, with NEON / Accelerate specialisations
  whose scalar fallback is the reference. NaN warm-up, deterministic output.
- **Execution engine.** Five order types (market, limit, IOC, FOK, stop),
  partial fills against an L1 book, two-clock latency (feed + order, optional
  seeded jitter), maker/taker fees and slippage, all in event time.
- **Portfolio ledger.** Average-cost accounting, realized and unrealized P&L,
  cash, equity curve, drawdowns, CAGR, volatility, Sharpe, Sortino, Calmar,
  win rate and profit factor. Runs shorter than a year refuse to annualise.
- **Work-stealing pool.** Persistent workers with a lock-free ring each, futex
  parking when idle, exact completion counting and cancellation that drains.
  Generation and every sweep share it.
- **Strategy AST.** A 64-node flat expression program with four rule slots, so a
  parameter sweep is a program copy rather than a new class.
- **Sweeps and walk-forward.** Two-axis EMA grid search with per-worker arena
  reuse, progress, cancellation and neighbourhood stability; rolling
  in-sample/out-of-sample windows.
- **Validation.** Deflated Sharpe ratio against the number of trials, circular
  block bootstrap of drawdown and terminal return, reproducible from a seed.
- **CLI judge** (`xylovane_cli`) for generating, inspecting, checksum-scanning,
  benchmarking datasets, running `backtest` and running `sweep` / `walk-forward`.
- **Swift bridge** (`libxylovane_bridge`) behind a header written for Swift 6
  C++ interop: no templates, no `std::string`, no `std::span`, no exceptions
  crossing the boundary.

## Requirements

| | |
|---|---|
| Compiler | Clang 16+ or GCC 13+ with C++23 support |
| CMake | 3.24 or newer |
| OS | macOS 14+ on Apple Silicon (target); Linux x86_64 (portable fallback — what this repository has actually been built and tested on) |
| Front end | Swift 6 with C++ interoperability, Xcode 16+ — for the bridge only |

No third-party dependencies. The only external library is Apple `Accelerate`,
located and linked automatically on macOS for arm64.

## Build and first run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Configure output verified on Linux x86_64 (CMake 4.5.1, GCC 13):

```
-- xylovane: build type Release, C++23, Apple Silicon=FALSE
-- xylovane: platform flags -march=native
```

Generate a million bars and inspect them:

```sh
./build/xylovane_cli gen bars /tmp/bars.xylovane 1000000 --threads 4 --seed 7
./build/xylovane_cli info /tmp/bars.xylovane
```

Real output of those two commands:

```
bars: 1000000 rows · 45.78 MiB · 1 chunks · 4 threads · 0.291 s · 3.44 M rows/s
path      : /tmp/bars.xylovane
format    : v1 · 6 columns · 1000000 rows
mapped    : 45.78 MiB
  [0] ts_ns    i64  timestamp  offset=512 stride=8 crc=yes
  [1] open     f64  price      offset=8000512 stride=8 crc=yes
  [2] high     f64  price      offset=16000512 stride=8 crc=yes
  [3] low      f64  price      offset=24000512 stride=8 crc=yes
  [4] close    f64  price      offset=32000512 stride=8 crc=yes
  [5] volume   f64  volume     offset=40000512 stride=8 crc=yes
checksums : verified
```

Run a strategy through the execution engine:

```sh
./build/xylovane_cli gen bars /tmp/bars.xylovane 200000 --threads 4 --seed 7
./build/xylovane_cli backtest /tmp/bars.xylovane --strategy ema_cross
```

```
dataset   : /tmp/bars.xylovane (bars, 200000 events)
strategy  : ema_cross
engine    : feed 20.0 us, order 50.0 us, jitter 0.0 us
execution : slippage 0.00 bps, taker fee 0.00 bps, maker fee 0.00 bps
throughput: 49825188 events/s in 0.004 s
orders    : 5299 submitted, 5299 filled, 0 rejected, 0 cancelled
fills     : 5299 (0 left a remainder)
latency   : p50 60000000.0 us, p99 60000000.0 us, p99.9 60000000.0 us, max 60000000.0 us (5299 samples)
equity    : 1000000.00 -> 914414.46 (-8.559 %)
ledger    : realized -84148.02, unrealized -1437.52, fees 0.00, position 8456.000000
risk      : CAGR -20.953 %, vol 46.515 %, Sharpe -0.273, Sortino -0.386
drawdown  : 30.795 % (Calmar -0.680)
trades    : 5298 closing fills, win rate 30.16 %, profit factor 0.985
invariants: 0 violations
```

The p50 latency looks huge because it is event-clock time: the bars are one
minute apart, so an order decided on one bar can only fill on the next, and no
configured latency below 60 s can be observed. Use a tick dataset to see latency
that is not quantised by the bar interval. `ema_cross` is a demo strategy with
no edge; the loss above is synthetic noise, not a result about markets. A
`0 violations` line means the engine's own invariants held on every fill.

Then stream every column back to re-check its checksum:

```sh
./build/xylovane_cli scan /tmp/bars.xylovane --verify
```

```
checksum  : crc32c 0xb643ea7c
rows      : 1000000
scan      : 45.78 MiB in 0.009 s · 5.60 GB/s · 116.66 M rows/s
latency   : 0.8 ns/row · block p50 0.05 ms · p99 0.05 ms · p99.9 0.05 ms
price     : first 100.0000 · last 107.7200 · min 65.9700 · max 146.1400 · mean 97.7960
integrity : all column checksums verified
map       : 0.001 ms
```

Absorbing I/O and padding, `scan` is a sequential CRC32C pass over the mapped
columns; the 0.8 ns/row is what that pass measures on this host.

## Tests

```sh
ctest --test-dir build --output-on-failure
```

Or run the binary directly for per-case output:

```sh
./build/xylovane_tests
```

90 cases / 35,276 checks cover the format layout, CRC32C vectors, writer
atomicity, open-time validation failures, mapping and column access, generator
determinism and market invariants, indicator formulas against scalar
references, arena and ring-buffer behaviour, order matching and latency,
portfolio accounting identity and every reported metric, thread-pool
completeness and cancellation, AST node semantics, sweep coverage and
thread-count determinism, walk-forward windows and the validation helpers. All
pass on Linux x86_64 in a Release build; the suite is also kept green under
`-Werror` and under AddressSanitizer + UndefinedBehaviorSanitizer (see
[docs/how-to/build-and-test.md](docs/how-to/build-and-test.md)).

## Build targets

| Target | Artifact | Purpose |
|---|---|---|
| `xylovane` | `libxylovane.a` | Storage, generation, CRC, indicators, engine, portfolio |
| `xylovane_cli` | `xylovane_cli` | Generate / inspect / scan / benchmark / backtest from a shell |
| `xylovane_bridge` | `libxylovane_bridge.so` \| `.dylib` | Swift interop library |
| `xylovane_tests` | `xylovane_tests` | Verification suite (also registered with CTest) |

## Measured performance

Measured on **Linux x86_64, portable fallback path, 4 threads, Release with
LTO** — not on Apple Silicon. No Apple Silicon numbers are quoted here because
this code has not run on an Apple Silicon machine yet.

```sh
./build/xylovane_cli bench --bars 2000000 --ticks 20000000 --threads 4 --dir /tmp/xyv-docs
```

```
arch      : x86_64 · portable fallback
cache line: 64 bytes

bars  : 2000000 bars in 0.421 s → 4.75 M bars/s · 91.55 MiB · 4 threads
ticks : 20000000 events in 1.641 s → 12.19 M events/s · 572.21 MiB · 4 threads
checksum  : crc32c 0x11b24bfe

/tmp/xyv-docs/xylovane-bench-bars.xylovane
  map     : 0.020 ms for 2000000 rows (no parse, no copy)
  scan    : 91.55 MiB in 0.019 s → 5.13 GB/s · 106.81 M rows/s
  latency : 0.8 ns/row · block p50 0.05 ms · p99 0.06 ms · p99.9 0.06 ms
  price   : first 100.0000 · last 573.7300 · min 99.2500 · max 578.7400 · mean 240.0625
  integrity: verified
checksum  : crc32c 0x29c8213b

/tmp/xyv-docs/xylovane-bench-ticks.xylovane
  map     : 0.017 ms for 20000000 rows (no parse, no copy)
  scan    : 572.20 MiB in 0.114 s → 5.24 GB/s · 174.70 M rows/s
  latency : 0.8 ns/row · block p50 0.05 ms · p99 0.06 ms · p99.9 0.06 ms
  price   : first 99.8200 · last 39.9000 · min 18.5700 · max 191.4500 · mean 54.8050
  integrity: verified
```

Treat these as one run of one host with the data already in page cache, not as
a specification. Run-to-run variation of a few percent is normal.

## Repository layout

```
Package.swift              Swift 6 package: CXylovaneBridge, XylovaneKit, app
include/xylovane/          public C++ headers (format, store, generator,
                           indicators, engine, portfolio, strategies, memory)
include/module.modulemap   CXylovaneBridge module for Swift (and Xcode)
include/xylovane_bridge/   Swift-importable header
src/                       store, generator, CRC32C, indicators, engine,
                           portfolio
bridge/                    Swift interop shim
benchmarks/                xylovane_cli
tests/                     verification suite (C++ and the bridge)
Sources/XylovaneKit/       Swift wrapper: datasets, programs, runs, sweeps
Tests/XylovaneKitTests/    `swift test` against the real engine
app/XylovaneApp/           SwiftUI + Metal app and its XcodeGen spec
scripts/                   build_xcframework.sh
docs/                      tutorials, how-to, reference, explanation
```

## Swift quick start

```bash
swift build            # CXylovaneBridge (C++23) + XylovaneKit
swift test             # 11 Swift tests running the real engine
cd app/XylovaneApp && xcodegen generate && open XylovaneApp.xcodeproj
```

On Apple platforms the package builds the engine from source; on Linux it builds
the two libraries and skips the app, which needs SwiftUI and Metal. Full detail,
including the xcframework and what is not verified:
[docs/how-to/apple-silicon-app.md](docs/how-to/apple-silicon-app.md).

## What is not here yet

- A built and verified app binary: `app/XylovaneApp` and
  `scripts/build_xcframework.sh` need macOS with Xcode, which this environment
  does not have. On Linux only `swiftc -parse` runs over the app sources, so
  treat the first Xcode build as the real test.
- A faster sweep: the shared indicator cache is implemented and correct (cached
  and uncached sweeps are bit-identical) but measured 2-3 % *slower* on a
  200k-bar EMA grid, so `SweepSpec::cache_indicators` defaults to false. The
  reasoning is in [docs/reference/sweep-and-walk-forward.md](docs/reference/sweep-and-walk-forward.md).
- Multi-asset and multi-venue runs: the engine matches against one L1 book at a
  time and models no queue position or self-impact.
- Apple Silicon measurements. The arm64 paths (`-mcpu=native`, Accelerate,
  NEON, ARM CRC32) are compile-guarded in `include/xylovane/platform.hpp` but
  have not been built or benchmarked on Apple hardware here.
- `-ffast-math` is applied to `src/synthetic.cpp` only (synthetic data
  generation). Accounting paths are not compiled with it.

## Documentation

Start at [docs/README.md](docs/README.md). Shortest path:
[tutorial](docs/tutorials/quickstart.md) → [CLI reference](docs/reference/cli.md)
→ [file format](docs/reference/file-format.md) →
[architecture](docs/explanation/architecture.md).

## Licence

No licence file has been added yet, so this code is not licensed for reuse.
That is a decision for the repository owner, not something this project can
assume. See `CHANGELOG.md` for what each version contains.
