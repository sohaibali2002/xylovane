# Swift interop C API reference

`libxylovane_bridge` (source: `bridge/EngineBridge.cpp`, header:
`include/xylovane_bridge/XylovaneBridge.h`) is the only surface a SwiftUI app
needs. It follows rules that make it importable with Swift 6 C++ interop: no
templates, no `std::string`, no `std::span`, no exceptions crossing the
boundary, and every failure reported as a `Status` plus a thread-local message.

Module name for `import`: `CXylovaneBridge` (from `include/module.modulemap`;
it was `XylovaneBridge` in 0.3.0). Functions and types live in
`namespace xylovane_bridge`.

## `Status`

| Value | Number |
|---|---|
| `ok` | 0 |
| `invalid_argument` | 1 |
| `file_not_found` | 2 |
| `corrupt` | 3 |
| `unsupported` | 4 |
| `write_failed` | 5 |
| `empty` | 6 |

## Types

```cpp
struct ColumnView {
  const void* data;
  const char* name;
  std::int64_t count;
  std::int64_t stride_bytes;
  ColumnKind kind;
  ColumnRole role;
  std::int32_t index;
};

struct DatasetHandle { void* impl; };
```

`ColumnView::data` stays valid until `close_dataset`. `kind` and `role` reuse
`xylovane::ColumnKind` / `xylovane::ColumnRole` from `binary_format.hpp`, so
Swift sees the same enumerations the C++ core uses. A `ColumnView` for a missing
column has `data == nullptr` and `index == -1`.

## Opening data

| Function | Notes |
|---|---|
| `Status open_dataset(const char* path, DatasetHandle* out)` | Maps and validates; `file_not_found`, `corrupt`, `unsupported` on failure |
| `void close_dataset(DatasetHandle*)` | Unmaps and zeroes the handle; safe on a closed handle |
| `bool dataset_is_open(const DatasetHandle*)` | |
| `std::int64_t dataset_row_count(const DatasetHandle*)` | `0` when closed |
| `std::int32_t dataset_column_count(const DatasetHandle*)` | |
| `ColumnView dataset_column_at(const DatasetHandle*, std::int32_t index)` | By position |
| `ColumnView dataset_column_named(const DatasetHandle*, const char* name)` | By name |
| `ColumnView dataset_column_by_role(const DatasetHandle*, ColumnRole, std::int32_t nth)` | By semantic role |
| `std::int64_t dataset_mapped_bytes(const DatasetHandle*)` | |
| `bool dataset_verify_checksums(const DatasetHandle*)` | Streams every column; on `false`, read `last_error_message()` |

## Generating data

```cpp
struct BarGenParams { double start_price, annual_drift, annual_vol, vol_of_vol,
                             base_volume, tick_size;
                      std::int64_t start_ts_ns, bar_interval_ns;
                      std::uint32_t substeps, threads;
                      std::uint64_t seed; };

struct TickGenParams { double start_price, micro_vol, mean_reversion, spread_bps,
                              base_trade_size, tick_size;
                       std::int64_t start_ts_ns, bar_interval_ns;
                       std::uint32_t ticks_per_bar, threads;
                       std::uint64_t seed; };
```

| Function | Notes |
|---|---|
| `BarGenParams default_bar_gen_params()` | The same defaults as `SyntheticBarsParams` |
| `TickGenParams default_tick_gen_params()` | The same defaults as `SyntheticTicksParams` |
| `Status generate_bars(const char* path, std::int64_t rows, const BarGenParams*)` | Blocking |
| `Status generate_ticks(const char* path, std::int64_t rows, const TickGenParams*)` | Blocking |

Both generation calls run on the calling thread and block until done. Call them
off the main actor if the UI must stay responsive.

## Progress

| Function | Notes |
|---|---|
| `void progress_reset(std::int64_t total)` | Clears counters and sets the total |
| `std::uint64_t progress_processed()` | Rows finished so far |
| `std::uint64_t progress_total()` | |
| `std::int32_t progress_state()` | `0` idle, `1` running, `2` done, `3` failed |
| `double progress_fraction()` | `processed / total`, clamped to `[0, 1]` |

Counters are atomics with relaxed ordering; a UI may read them on any thread as
often as it likes.

## Diagnostics

| Function | Notes |
|---|---|
| `const char* last_error_message()` | Thread-local; valid until the next call on the same thread |
| `const char* bridge_version()` | Version string, e.g. `xylovane-bridge 0.3.0 (format v1)`; the number comes from `PROJECT_VERSION` in `CMakeLists.txt`, so it cannot drift |

## Backtests, validation and sweeps

Phase 6 adds an async sweep path to the boundary. One backtest is synchronous
(milliseconds); a grid sweep runs on its own thread so the UI never blocks.

| Function | Contract |
|---|---|
| `backtest_run(handle, BacktestConfig*, BacktestSummary*)` | Blocking EMA-cross run. Curve then readable through the pointers below. |
| `backtest_equity_curve(int64*)`, `backtest_equity_timestamps(int64*)` | Zero-copy pointers into the bridge's kept arena; valid until the next run or `close_dataset`. |
| `backtest_validate(mc_paths, block_size, trials, ValidationSummary*)` | Deflated Sharpe (deflated by `trials`) and block bootstrap over the last run's curve. |
| `sweep_start(handle, SweepConfig*)` | Starts the grid on a worker thread. Returns `invalid_argument` if a sweep is already running. |
| `sweep_cancel()` | Requests cancellation; unfinished cells are flagged, the state becomes 4. |
| `sweep_state()` | `0` idle, `1` running, `2` done, `3` failed, `4` cancelled. |
| `sweep_done()`, `sweep_total()`, `sweep_fraction()` | Lock-free progress: completed combinations, planned combinations, ratio. |
| `sweep_result_count()`, `sweep_entry_at(index, SweepEntry*)` | Per-cell results in grid order; `skipped`/`cancelled` flags are authoritative. |
| `sweep_best_index()` | Index of the winning cell, or `-1`. |
| `sweep_best_equity_curve(int64*)` | The winner's curve, run once more into a kept arena. |
| `sweep_error()` | Empty string unless a sweep thread failed. |

Pointers returned by `sweep_best_equity_curve` stay valid until the next
`sweep_start`. `SweepEntry::deflated_sharpe` is filled for the best entry only.

### Strategy programs (0.4.0)

The app builds strategies as data and hands them over whole.

```cpp
struct AstNodeView  { int32 op, lhs, rhs, period; double constant; };
struct AstProgramView {
  int32 node_count;                // 0...64
  int32 rules[4];                  // entry node per rule, or -1
  AstNodeView nodes[64];           // operands must reference earlier nodes
};
struct AstRunConfig { /* allocation, cash, costs, allow_short, latency, seed */ };
```

| Function | Contract |
|---|---|
| `ast_run(handle, AstRunConfig*, AstProgramView*, BacktestSummary*)` | Blocking run of a program. Replaces the curve behind `backtest_equity_curve` and the data behind `backtest_validate`. Returns `invalid_argument` for a malformed program, `unsupported` when the run itself did not complete. |
| `ast_program_valid(AstProgramView*)` | Same checks without running. |
| `ast_series_limit()` | Indicator columns the engine binds per program (12). |
| `ast_node_limit()`, `ast_no_node()` | Program capacity (64) and the "no operand" wire value (-1). |
| `ast_operator_arity(op)` | 0 for leaves and indicators, 1 for `logic_not`, 2 for everything else, -1 for an unknown number. |

`AstOperator` numbers every operator the engine understands; `EngineBridge.cpp`
`static_assert`s the mirror against `xylovane::AstOp`, so inserting an operator
in the engine breaks the bridge build instead of silently changing what the app
runs. `-1` is the wire value for "no operand"; the copy step translates it to the
engine's internal marker.

| Sweep accessor | Contract |
|---|---|
| `sweep_used_indicator_cache()` | 1 when the last sweep built a shared column cache. |
| `sweep_cached_series()`, `sweep_cached_bytes()` | Columns held and memory used, or 0 without a cache. |

`SweepConfig::indicator_cache` (`0`/`1`) selects the cache; it defaults to 0 in
the CLI because the cache measured slower than recomputing on x86_64.

## Linking

The build produces a shared library named `xylovane_bridge`
(`libxylovane_bridge.dylib` on macOS). It depends on `libxylovane.a` at build
time only, so shipping the dylib is enough. On macOS the build sets
`INSTALL_RPATH` to `@loader_path`, so embedding the dylib next to the app
executable works without extra configuration.
