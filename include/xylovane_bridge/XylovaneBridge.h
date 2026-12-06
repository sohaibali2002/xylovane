// Public C++ boundary for Swift 6 (SwiftUI / Metal front end).
//
// Rules this header follows so Swift can import it directly with C++
// interoperability enabled:
//   * only C-compatible value types: POD structs, enum class over int32_t,
//     const char*, raw pointers, fixed-width integers;
//   * no templates, no std::span, no std::string, no exceptions across the
//     boundary, no default arguments;
//   * every function is noexcept-clean and reports failure through Status plus
//     a thread-local last-error string;
//   * column data is returned as a raw const pointer into the memory mapping,
//     so SwiftUI/Metal bind it to an UnsafeBufferPointer with zero copies.
//
// Progress: generation runs for seconds; the UI polls progress_processed() /
// progress_total() from its own thread. These are lock-free atomics, safe to
// read at 120 Hz.
#pragma once

#include <cstdint>

#if defined(__GNUC__) || defined(__clang__)
#  define XYLOVANE_BRIDGE_API __attribute__((visibility("default")))
#else
#  define XYLOVANE_BRIDGE_API
#endif

namespace xylovane_bridge {

enum class Status : std::int32_t {
  ok = 0,
  invalid_argument = 1,
  file_not_found = 2,
  corrupt = 3,
  unsupported = 4,
  write_failed = 5,
  empty = 6,
};

enum class ColumnKind : std::int32_t {
  f64 = 0,
  f32 = 1,
  i64 = 2,
  i32 = 3,
  u64 = 4,
  u32 = 5,
  u16 = 6,
  i16 = 7,
  u8 = 8,
  i8 = 9,
  unknown = -1,
};

enum class ColumnRole : std::int32_t {
  other = 0,
  timestamp = 1,
  price = 2,
  volume = 3,
  side = 4,
  flag = 5,
  seq = 6,
};

// A read-only view of one column inside the open dataset's mapping.
// `data` stays valid until close_dataset().
struct ColumnView {
  const void* data;
  const char* name;
  std::int64_t count;
  std::int64_t stride_bytes;
  ColumnKind kind;
  ColumnRole role;
  std::int32_t index;
};

// Opaque owner. Swift keeps it as a value and passes its address.
struct DatasetHandle {
  void* impl;
};

// ------------------------------------------------------------------ data --
XYLOVANE_BRIDGE_API Status open_dataset(const char* path, DatasetHandle* out_handle);
XYLOVANE_BRIDGE_API void close_dataset(DatasetHandle* handle);
XYLOVANE_BRIDGE_API bool dataset_is_open(const DatasetHandle* handle);
XYLOVANE_BRIDGE_API std::int64_t dataset_row_count(const DatasetHandle* handle);
XYLOVANE_BRIDGE_API std::int32_t dataset_column_count(const DatasetHandle* handle);
XYLOVANE_BRIDGE_API ColumnView dataset_column_at(const DatasetHandle* handle, std::int32_t index);
XYLOVANE_BRIDGE_API ColumnView dataset_column_named(const DatasetHandle* handle, const char* name);
XYLOVANE_BRIDGE_API ColumnView dataset_column_by_role(const DatasetHandle* handle, ColumnRole role,
                                                 std::int32_t nth);
XYLOVANE_BRIDGE_API std::int64_t dataset_mapped_bytes(const DatasetHandle* handle);
XYLOVANE_BRIDGE_API bool dataset_verify_checksums(const DatasetHandle* handle);

// ------------------------------------------------------------- synthetic --
struct BarGenParams {
  double start_price;
  double annual_drift;
  double annual_vol;
  double vol_of_vol;
  double base_volume;
  double tick_size;
  std::int64_t start_ts_ns;
  std::int64_t bar_interval_ns;
  std::uint32_t substeps;
  std::uint32_t threads;
  std::uint64_t seed;
};

struct TickGenParams {
  double start_price;
  double micro_vol;
  double mean_reversion;
  double spread_bps;
  double base_trade_size;
  double tick_size;
  std::int64_t start_ts_ns;
  std::int64_t bar_interval_ns;
  std::uint32_t ticks_per_bar;
  std::uint32_t threads;
  std::uint64_t seed;
};

XYLOVANE_BRIDGE_API BarGenParams default_bar_gen_params();
XYLOVANE_BRIDGE_API TickGenParams default_tick_gen_params();

// Blocking; streams progress into the counters below.
XYLOVANE_BRIDGE_API Status generate_bars(const char* path, std::int64_t rows,
                                    const BarGenParams* params);
XYLOVANE_BRIDGE_API Status generate_ticks(const char* path, std::int64_t rows,
                                     const TickGenParams* params);

// -------------------------------------------------------------- progress --
XYLOVANE_BRIDGE_API void progress_reset(std::int64_t total);
XYLOVANE_BRIDGE_API std::uint64_t progress_processed();
XYLOVANE_BRIDGE_API std::uint64_t progress_total();
XYLOVANE_BRIDGE_API std::int32_t progress_state();  // 0 idle, 1 running, 2 done, 3 failed
XYLOVANE_BRIDGE_API double progress_fraction();

// ------------------------------------------------------------ diagnostics --
XYLOVANE_BRIDGE_API const char* last_error_message();
XYLOVANE_BRIDGE_API const char* bridge_version();

}  // namespace xylovane_bridge
