# Swift interop C API reference

`libxylovane_bridge` (source: `bridge/EngineBridge.cpp`, header:
`include/xylovane_bridge/XylovaneBridge.h`) is the only surface a SwiftUI app
needs. It follows rules that make it importable with Swift 6 C++ interop: no
templates, no `std::string`, no `std::span`, no exceptions crossing the
boundary, and every failure reported as a `Status` plus a thread-local message.

Module name for `import`: `XylovaneBridge` (from
`include/xylovane_bridge/module.modulemap`). Functions and types live in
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
| `const char* bridge_version()` | Version string, e.g. `xylovane-bridge 0.2.0 (format v1)`; the number comes from `PROJECT_VERSION` in `CMakeLists.txt`, so it cannot drift |

## Linking

The build produces a shared library named `xylovane_bridge`
(`libxylovane_bridge.dylib` on macOS). It depends on `libxylovane.a` at build
time only, so shipping the dylib is enough. On macOS the build sets
`INSTALL_RPATH` to `@loader_path`, so embedding the dylib next to the app
executable works without extra configuration.
