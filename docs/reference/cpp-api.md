# C++ API reference

Everything public lives in `namespace xylovane` under `include/xylovane/`. The
library builds with C++23 and no external dependencies; on arm64 macOS it links
`Accelerate`.

## `platform.hpp`

| Name | Kind | Meaning |
|---|---|---|
| `XYLOVANE_APPLE_SILICON` | macro `0`/`1` | Compiled for arm64 macOS |
| `XYLOVANE_HAS_NEON` | macro | NEON intrinsics available |
| `XYLOVANE_HAS_ACCELERATE` | macro | `Accelerate/Accelerate.h` is includable |
| `XYLOVANE_CACHE_LINE` | macro | `128` on Apple Silicon, `64` otherwise |
| `kCacheLine` | `constexpr std::size_t` | Value of `XYLOVANE_CACHE_LINE` |
| `XYLOVANE_FORCE_INLINE`, `XYLOVANE_NOINLINE`, `XYLOVANE_RESTRICT`, `XYLOVANE_HOT`, `XYLOVANE_COLD` | macros | Hot-path annotations; portable fallbacks on non-Clang |
| `prefetch_read(const void*)`, `prefetch_write(const void*)` | inline funcs | Cache prefetch hints, no-ops without support |

## `aligned.hpp`

| Name | Meaning |
|---|---|
| `kCacheLineSize` | aliases `kCacheLine` |
| `align_up(std::size_t value, std::size_t alignment)` | Rounds up to a multiple |
| `is_aligned(const void* p, std::size_t alignment = kCacheLineSize)` | Pointer alignment test |
| `AlignedAllocator<T, Alignment>` | Allocator for cache-line-aligned containers |
| `CacheLinePadded<T>` | `alignas(kCacheLineSize)` wrapper that keeps two counters on separate lines |

## `crc32c.hpp`

```cpp
std::uint32_t crc32c(const void* data, std::size_t bytes, std::uint32_t seed = 0) noexcept;
```

CRC32C (Castagnoli). Streaming-friendly: pass the previous result as `seed`.
`crc32c(nullptr, 0) == 0`, `crc32c("123456789", 9) == 0xE3069283`. Uses the
ARMv8 CRC extension or x86 SSE4.2 when available; the software slicer is a
fallback.

## `binary_format.hpp`

Constants: `kMagic` (`"XYLOVANE"`), `kFormatVersion` (`1`), `kEndianTag`
(`0x01020304`), `kHeaderBytes` (`128`), `kColumnTableOffset` (`128`),
`kColumnAlign` (`64`), `kMaxColumns` (`64`), `kColumnNameCapacity` (`24`).

| Type | Notes |
|---|---|
| `enum class ColumnKind : u8` | `f64 0`, `f32 1`, `i64 2`, `i32 3`, `u64 4`, `u32 5`, `u16 6`, `i16 7`, `u8 8`, `i8 9` |
| `enum class ColumnRole : u8` | `other 0`, `timestamp 1`, `price 2`, `volume 3`, `side 4`, `flag 5`, `seq 6` |
| `struct ColumnSpec` | `{std::string_view name; ColumnKind kind; ColumnRole role;}` |
| `struct StoreHeader` | 128 bytes, `alignas(64)`; see [file format](file-format.md) |
| `struct ColumnDesc` | 64 bytes, `alignas(64)`; see [file format](file-format.md) |
| `enum class StoreStatus : i32` | `ok 0`, `open_failed 1`, `stat_failed 2`, `empty_file 3`, `map_failed 4`, `too_small 5`, `bad_magic 6`, `bad_version 7`, `bad_endian 8`, `bad_header_crc 9`, `bad_table_crc 10`, `bad_layout 11`, `bad_column 12`, `unsupported_kind 13`, `too_many_columns 14`, `name_too_long 15`, `duplicate_column 16`, `invalid_schema 17`, `write_failed 18`, `truncate_failed 19`, `sync_failed 20`, `rename_failed 21`, `kind_mismatch 22`, `data_crc_mismatch 23`, `unsupported 24`, `not_open 25` |
| `column_kind_of<T>::value`, `column_kind_v<T>` | Maps a primitive type to its `ColumnKind` |
| `status_message(StoreStatus)` | `const char*` human-readable text, e.g. `"not a Xylovane dataset (bad magic)"` |
| `kind_name(ColumnKind)` | `const char*` name such as `"f64"` |

`StoreHeader` and `ColumnDesc` sizes are enforced by `static_assert`.

## `records.hpp`

`Bar { i64 ts_ns; f64 open, high, low, close, volume; }` (48 bytes) and
`Tick { i64 ts_ns; f64 price, size; i8 side; u8 type; u32 seq; }` (32 bytes) are
the logical record shapes, plus `kBarSchema` / `kTickSchema` (arrays of
`ColumnSpec`) and the `BarColumn` / `TickColumn` index enums.

## `data_store.hpp`

### `DatasetSchema`

```cpp
explicit DatasetSchema(std::uint64_t rows = 0) noexcept;
DatasetSchema& add(std::string_view name, ColumnKind kind,
                   ColumnRole role = ColumnRole::other);
DatasetSchema& add_all(std::span<const ColumnSpec> specs);
DatasetSchema& set_rows(std::uint64_t rows) noexcept;
std::uint64_t rows() const noexcept;
std::size_t size() const noexcept;
const std::string& name(std::size_t index) const;
ColumnKind kind(std::size_t index) const noexcept;
ColumnRole role(std::size_t index) const noexcept;
```

`add` returns `*this`, so schemas are built in one expression.

### `compute_layout`

```cpp
LayoutResult compute_layout(const DatasetSchema& schema);
```

Returns `StoreLayout { std::vector<u64> offsets; u64 data_offset; u64 file_bytes; }`
plus a status and message. Useful to size a buffer or to check a schema before
writing.

### `DatasetFileWriter`

```cpp
static WriterResult create(std::string_view path, const DatasetSchema& schema,
                           bool compute_checksums = true);
std::uint64_t rows() const noexcept;
std::size_t column_count() const noexcept;
std::int32_t column_index(std::string_view name) const noexcept;
std::uint64_t file_bytes() const noexcept;
const std::string& error() const noexcept;
void* column_data(std::size_t index) const noexcept;
std::uint64_t column_bytes(std::size_t index) const noexcept;
template <class T> std::span<T> column(std::size_t index) const noexcept;
template <class T> std::span<T> column(std::string_view name) const noexcept;
bool commit() noexcept;
void abort() noexcept;
```

`create` sizes and maps the temp file immediately, so `column<T>()` returns
spans the caller fills in place. `column<T>()` returns an empty span when the
index is out of range or the column kind does not match `T`. `commit()` seals
the header and table, computes checksums when requested, syncs and renames;
`abort()` discards the temp file. Non-copyable.

### `MappedDataset`

```cpp
enum class Advice { sequential, random, willneed };

static StoreResult open(std::string_view path);
std::uint64_t rows() const noexcept;
std::uint32_t column_count() const noexcept;
const StoreHeader& header() const noexcept;
const ColumnDesc& column_desc(std::uint32_t index) const noexcept;
const std::uint8_t* base() const noexcept;
std::uint64_t mapped_bytes() const noexcept;
const std::string& path() const noexcept;
std::int32_t find(std::string_view name) const noexcept;
std::int32_t find_role(ColumnRole role, std::uint32_t nth = 0) const noexcept;
const void* column_data(std::uint32_t index) const noexcept;
std::uint64_t column_bytes(std::uint32_t index) const noexcept;
template <class T> std::span<const T> column(std::uint32_t index) const noexcept;
template <class T> std::span<const T> column(std::string_view name) const noexcept;
template <class T> std::span<const T> column_by_role(ColumnRole role,
                                                    std::uint32_t nth = 0) const noexcept;
bool verify_checksums(std::string* error = nullptr) const;
bool advise(Advice advice) const noexcept;
```

`open` maps read-only and validates the header, table and every descriptor
before returning. Column spans point straight into the mapping and stay valid
until destruction. `find`/`find_role` return `-1` when absent.
`verify_checksums` streams every column; on mismatch it returns `false` and, if
`error` is non-null, writes the failing column name.

### Result types

`WriterResult`, `StoreResult` and `LayoutResult` each carry the value plus
`status` and `message`, and expose `ok()`. Nothing throws; the store reports
failure through these values.

## `synthetic.hpp`

```cpp
struct SyntheticBarsParams { /* …seeded GBM + OU vol… */ };
struct SyntheticTicksParams { /* …mean-reverting ticks… */ };
struct GenReport { bool ok; StoreStatus status; std::string message; double seconds;
                   std::uint64_t rows, file_bytes; std::uint32_t chunks, threads;
                   double rows_per_second() const noexcept; };

GenReport generate_bars(std::string_view path, std::uint64_t rows,
                        const SyntheticBarsParams& params = {},
                        AtomicProgress* progress = nullptr,
                        bool compute_checksums = true);
GenReport generate_ticks(std::string_view path, std::uint64_t rows,
                         const SyntheticTicksParams& params = {},
                         AtomicProgress* progress = nullptr,
                         bool compute_checksums = true);
std::uint32_t resolve_thread_count(std::uint32_t requested) noexcept;
```

`threads = 0` means one worker per hardware thread. `rows_per_chunk` defaults to
`1 << 20` rows. Each chunk is seeded from `(seed, chunk index)`, so the output
does not depend on how many threads run or how the work was split. `progress`,
when given, is advanced as chunks complete. `AtomicProgress` is
`std::atomic<std::uint64_t>`.

## `memory.hpp`

| Symbol | Description |
|---|---|
| `ArenaAllocator(bytes, alignment = kCacheLineSize)` | One aligned block, bump-allocated; `allocate`, `allocate_array<T>(n)`, `reset()`, `valid()`, `capacity()`, `used()`, `peak()`, `allocations()`, `failures()` |
| `SPSCRingBuffer<T, Capacity>` | Lock-free single-producer/single-consumer queue; `try_push`, `push_unchecked`, `try_pop`, `peek`, `size`, `empty`, `full` |
| `kFalseSharingPad` | `128`; the pad between ring-buffer indices |

`Capacity` must be a power of two; all slots are usable because the indices are
monotonic counters. The arena's aligned `new[]` is paired with the aligned form
of `operator delete[]` (a type mismatch here was caught by ASan).

## `indicators.hpp`

`sma`, `ema`, `rolling_stddev`, `bollinger`, `rsi`, `atr`, `sum_span`. Every
kernel takes `std::span<const double>` and writes a span of the same length,
filling warm-up entries with `NaN` and returning `false` instead of touching
invalid memory. Formulas, tolerances and the SIMD dispatch are on the
[indicators reference](indicators.md).

## `order_book.hpp`

| Symbol | Description |
|---|---|
| `enum class Side : i8` | `buy 1`, `sell -1`; `opposite(Side)` |
| `enum class OrderType : u8` | `market`, `limit`, `stop`, `ioc`, `fok` |
| `enum class OrderStatus : u8` | `new_order`, `pending`, `resting`, `partially_filled`, `filled`, `cancelled`, `rejected` |
| `struct OrderRequest` | `side`, `type`, `quantity`, `price`, `client_id` |
| `struct Fill` | `order_id`, `client_id`, `side`, `price`, `quantity`, `fee`, `maker`, `ts_ns`, `event_index` |
| `struct OrderState` | Request, status, filled quantity, VWAP fields, timestamps, `fill_count`, `rejection_reason` |
| `L1Book` | Best bid/ask with resting size; `update_quote`, `on_trade`, `top_of_book`, `consume` |
| `kReject*` | `kRejectBadQuantity`, `kRejectNoDepth`, `kRejectBookEmpty`, `kRejectFillOrKill`, `kRejectNoSlot` |

## `engine.hpp`

`MarketEvent`, `ExecutionConfig`, `RunRange`, `LatencyStats`, `RunStatus`,
`BacktestResult`, `StrategyContext`, `StrategyConcept`, `ExecutionEngine`,
`run_bars<Strategy>`, `run_ticks<Strategy>`, plus the windowed and arena-reusing
forms `run_bars(dataset, strategy, config, RunRange)`,
`run_bars_in_arena(dataset, strategy, config, arena, range)` and their tick
equivalents, and `execution_arena_bytes(rows, config)`.

`BacktestResult::equity_curve` / `equity_timestamps` point into the run arena and
are filled only for an arena-reusing run, where the caller owns that arena; the
curve of a local-arena run would dangle and is therefore not published. Full
field tables are on the [engine reference](engine-api.md).

## `portfolio.hpp`

`PortfolioConfig`, `Metrics`, `Portfolio`, `compute_metrics`, `percentile`.
Accounting equations and metric definitions are on the
[portfolio reference](portfolio-and-metrics.md).

## `strategies.hpp`

`EmaCrossConfig`/`EmaCrossStrategy` (bars) and
`MeanReversionConfig`/`MeanReversionStrategy` (ticks): the two reference
strategies the CLI runs. Demonstrations of the interface, not tuned systems.

## `thread_pool.hpp`

`ThreadPool`, `shared_pool()`, `pool_for(threads)`, `worker_index()`. Persistent
work-stealing workers with lock-free per-worker rings, futex parking and exact
completion counting. Contracts and cost model: [thread pool reference](thread-pool.md).

## `strategy_ast.hpp`

`AstOp`, `AstNode`, `AstProgram`, `AstStrategy`, `AstStrategyConfig`,
`make_ema_cross_program`, `make_rsi_program`. Flat, allocation-free strategy
programs for sweeps. Rule semantics: [strategy AST reference](strategy-ast.md).

0.4.0 adds `AstSeriesSource` and `AstStrategy::bind_series` (a strategy can bind
indicator columns computed elsewhere instead of allocating its own, and
`series_count()` reports how many it bound) plus `compute_indicator_column`, the
one implementation shared by a strategy's `on_start` and the sweep cache.

## `sweep.hpp`

`SweepAxis`, `SweepSpec`, `SweepPoint`, `SweepReport`, `run_sweep`,
`run_sweep_range`, `sweep_score`, `annotate_stability`, `WalkForwardSpec`,
`WalkForwardWindow`, `WalkForwardReport`, `run_walk_forward`, and 0.4.0's
`IndicatorKey`, `IndicatorCache`, `collect_indicator_keys`. Grid search and
rolling walk-forward on the pool: [sweep reference](sweep-and-walk-forward.md).
`run_sweep_range` takes an optional `const IndicatorCache*` so walk-forward can
build one cache for all its windows.

## `validation.hpp`

`ValidationConfig`, `ValidationReport`, `normal_cdf`, `normal_quantile`,
`return_skewness`, `return_kurtosis`, `sharpe_per_sample`,
`deflated_sharpe_ratio`, `validate_curve`, `drawdown_series`, `max_drawdown`.
Formulas and the honest reading: [validation reference](validation.md).

## Example

```cpp
#include "xylovane/data_store.hpp"
#include "xylovane/records.hpp"
#include "xylovane/synthetic.hpp"

using namespace xylovane;

auto report = generate_bars("/tmp/demo.xylovane", 1'000, {});
if (!report.ok) return 1;

auto opened = MappedDataset::open("/tmp/demo.xylovane");
if (!opened.ok()) return 1;

auto close = opened.dataset->column<double>("close");
if (!close.empty()) { /* sequential read of 1'000 prices */ }
```

This compiles against the installed headers and links `libxylovane.a` (plus
`-framework Accelerate` on arm64 macOS).
