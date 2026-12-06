// Implementation of the Swift-facing boundary. All C++ types stay behind
// opaque handles; nothing here is templated or allocates in a column access.
#include "xylovane_bridge/XylovaneBridge.h"

#include <atomic>
#include <memory>
#include <string>

#include "xylovane/data_store.hpp"
#include "xylovane/platform.hpp"
#include "xylovane/synthetic.hpp"

namespace xylovane_bridge {
namespace {

// Generation progress: one job at a time, which is what the UI drives.
alignas(XYLOVANE_CACHE_LINE) std::atomic<std::uint64_t> g_processed{0};
alignas(XYLOVANE_CACHE_LINE) std::atomic<std::uint64_t> g_total{0};
alignas(XYLOVANE_CACHE_LINE) std::atomic<std::int32_t> g_state{0};

constexpr std::int32_t kStateIdle = 0;
constexpr std::int32_t kStateRunning = 1;
constexpr std::int32_t kStateDone = 2;
constexpr std::int32_t kStateFailed = 3;

thread_local std::string t_last_error;

void set_error(std::string message) { t_last_error = std::move(message); }
void clear_error() { t_last_error.clear(); }

struct DatasetHandleImpl {
  std::unique_ptr<xylovane::MappedDataset> dataset;
};

DatasetHandleImpl* impl_of(const DatasetHandle* handle) {
  return handle == nullptr ? nullptr : static_cast<DatasetHandleImpl*>(handle->impl);
}

Status map_status(xylovane::StoreStatus status) {
  switch (status) {
    case xylovane::StoreStatus::ok: return Status::ok;
    case xylovane::StoreStatus::open_failed: return Status::file_not_found;
    case xylovane::StoreStatus::empty_file: return Status::empty;
    case xylovane::StoreStatus::unsupported: return Status::unsupported;
    case xylovane::StoreStatus::invalid_schema: return Status::invalid_argument;
    case xylovane::StoreStatus::too_many_columns:
    case xylovane::StoreStatus::name_too_long:
    case xylovane::StoreStatus::duplicate_column:
      return Status::invalid_argument;
    case xylovane::StoreStatus::write_failed:
    case xylovane::StoreStatus::truncate_failed:
    case xylovane::StoreStatus::sync_failed:
    case xylovane::StoreStatus::rename_failed:
      return Status::write_failed;
    case xylovane::StoreStatus::kind_mismatch:
      return Status::invalid_argument;
    default: return Status::corrupt;
  }
}

ColumnKind map_kind(xylovane::ColumnKind kind) {
  switch (kind) {
    case xylovane::ColumnKind::f64: return ColumnKind::f64;
    case xylovane::ColumnKind::f32: return ColumnKind::f32;
    case xylovane::ColumnKind::i64: return ColumnKind::i64;
    case xylovane::ColumnKind::i32: return ColumnKind::i32;
    case xylovane::ColumnKind::u64: return ColumnKind::u64;
    case xylovane::ColumnKind::u32: return ColumnKind::u32;
    case xylovane::ColumnKind::u16: return ColumnKind::u16;
    case xylovane::ColumnKind::i16: return ColumnKind::i16;
    case xylovane::ColumnKind::u8: return ColumnKind::u8;
    case xylovane::ColumnKind::i8: return ColumnKind::i8;
  }
  return ColumnKind::unknown;
}

ColumnRole map_role(xylovane::ColumnRole role) {
  switch (role) {
    case xylovane::ColumnRole::other: return ColumnRole::other;
    case xylovane::ColumnRole::timestamp: return ColumnRole::timestamp;
    case xylovane::ColumnRole::price: return ColumnRole::price;
    case xylovane::ColumnRole::volume: return ColumnRole::volume;
    case xylovane::ColumnRole::side: return ColumnRole::side;
    case xylovane::ColumnRole::flag: return ColumnRole::flag;
    case xylovane::ColumnRole::seq: return ColumnRole::seq;
  }
  return ColumnRole::other;
}

ColumnView empty_view() {
  ColumnView view{};
  view.data = nullptr;
  view.name = "";
  view.count = 0;
  view.stride_bytes = 0;
  view.kind = ColumnKind::unknown;
  view.role = ColumnRole::other;
  view.index = -1;
  return view;
}

}  // namespace

// ------------------------------------------------------------------ data --
Status open_dataset(const char* path, DatasetHandle* out_handle) {
  if (path == nullptr || out_handle == nullptr) {
    set_error("open_dataset: null argument");
    return Status::invalid_argument;
  }
  out_handle->impl = nullptr;

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  if (!opened.ok()) {
    set_error(opened.message);
    return map_status(opened.status);
  }

  auto impl = std::make_unique<DatasetHandleImpl>();
  impl->dataset = std::move(opened.dataset);
  out_handle->impl = impl.release();
  clear_error();
  return Status::ok;
}

void close_dataset(DatasetHandle* handle) {
  if (handle == nullptr) return;
  delete static_cast<DatasetHandleImpl*>(handle->impl);
  handle->impl = nullptr;
}

bool dataset_is_open(const DatasetHandle* handle) { return impl_of(handle) != nullptr; }

std::int64_t dataset_row_count(const DatasetHandle* handle) {
  const DatasetHandleImpl* impl = impl_of(handle);
  return impl == nullptr ? 0 : static_cast<std::int64_t>(impl->dataset->rows());
}

std::int32_t dataset_column_count(const DatasetHandle* handle) {
  const DatasetHandleImpl* impl = impl_of(handle);
  return impl == nullptr ? 0 : static_cast<std::int32_t>(impl->dataset->column_count());
}

ColumnView dataset_column_at(const DatasetHandle* handle, std::int32_t index) {
  const DatasetHandleImpl* impl = impl_of(handle);
  if (impl == nullptr || index < 0 ||
      static_cast<std::uint32_t>(index) >= impl->dataset->column_count()) {
    return empty_view();
  }
  const auto i = static_cast<std::uint32_t>(index);
  const xylovane::ColumnDesc& desc = impl->dataset->column_desc(i);
  ColumnView view{};
  view.data = impl->dataset->column_data(i);
  view.name = desc.name;
  view.count = static_cast<std::int64_t>(desc.count);
  view.stride_bytes = static_cast<std::int64_t>(desc.stride);
  view.kind = map_kind(static_cast<xylovane::ColumnKind>(desc.kind));
  view.role = map_role(static_cast<xylovane::ColumnRole>(desc.role));
  view.index = index;
  return view;
}

ColumnView dataset_column_named(const DatasetHandle* handle, const char* name) {
  const DatasetHandleImpl* impl = impl_of(handle);
  if (impl == nullptr || name == nullptr) return empty_view();
  return dataset_column_at(handle, impl->dataset->find(name));
}

ColumnView dataset_column_by_role(const DatasetHandle* handle, ColumnRole role, std::int32_t nth) {
  const DatasetHandleImpl* impl = impl_of(handle);
  if (impl == nullptr || nth < 0) return empty_view();
  const xylovane::ColumnRole native = static_cast<xylovane::ColumnRole>(static_cast<int>(role));
  return dataset_column_at(handle,
                           impl->dataset->find_role(native, static_cast<std::uint32_t>(nth)));
}

std::int64_t dataset_mapped_bytes(const DatasetHandle* handle) {
  const DatasetHandleImpl* impl = impl_of(handle);
  return impl == nullptr ? 0 : static_cast<std::int64_t>(impl->dataset->mapped_bytes());
}

bool dataset_verify_checksums(const DatasetHandle* handle) {
  const DatasetHandleImpl* impl = impl_of(handle);
  if (impl == nullptr) {
    set_error("dataset_verify_checksums: no dataset open");
    return false;
  }
  std::string error;
  const bool ok = impl->dataset->verify_checksums(&error);
  if (!ok) set_error(error);
  return ok;
}

// ------------------------------------------------------------- synthetic --
BarGenParams default_bar_gen_params() {
  const xylovane::SyntheticBarsParams defaults{};
  BarGenParams params{};
  params.start_price = defaults.start_price;
  params.annual_drift = defaults.annual_drift;
  params.annual_vol = defaults.annual_vol;
  params.vol_of_vol = defaults.vol_of_vol;
  params.base_volume = defaults.base_volume;
  params.tick_size = defaults.tick_size;
  params.start_ts_ns = defaults.start_ts_ns;
  params.bar_interval_ns = defaults.bar_interval_ns;
  params.substeps = defaults.substeps;
  params.threads = defaults.threads;
  params.seed = defaults.seed;
  return params;
}

TickGenParams default_tick_gen_params() {
  const xylovane::SyntheticTicksParams defaults{};
  TickGenParams params{};
  params.start_price = defaults.start_price;
  params.micro_vol = defaults.micro_vol;
  params.mean_reversion = defaults.mean_reversion;
  params.spread_bps = defaults.spread_bps;
  params.base_trade_size = defaults.base_trade_size;
  params.tick_size = defaults.tick_size;
  params.start_ts_ns = defaults.start_ts_ns;
  params.bar_interval_ns = defaults.bar_interval_ns;
  params.ticks_per_bar = defaults.ticks_per_bar;
  params.threads = defaults.threads;
  params.seed = defaults.seed;
  return params;
}

Status generate_bars(const char* path, std::int64_t rows, const BarGenParams* params) {
  if (path == nullptr || rows <= 0) {
    set_error("generate_bars: invalid argument");
    return Status::invalid_argument;
  }
  xylovane::SyntheticBarsParams native{};
  if (params != nullptr) {
    native.start_price = params->start_price;
    native.annual_drift = params->annual_drift;
    native.annual_vol = params->annual_vol;
    native.vol_of_vol = params->vol_of_vol;
    native.base_volume = params->base_volume;
    native.tick_size = params->tick_size;
    native.start_ts_ns = params->start_ts_ns;
    native.bar_interval_ns = params->bar_interval_ns;
    native.substeps = params->substeps;
    native.threads = params->threads;
    native.seed = params->seed;
  }

  g_total.store(static_cast<std::uint64_t>(rows), std::memory_order_relaxed);
  g_processed.store(0, std::memory_order_relaxed);
  g_state.store(kStateRunning, std::memory_order_release);

  xylovane::GenReport report = xylovane::generate_bars(path, static_cast<std::uint64_t>(rows), native,
                                             &g_processed);
  g_state.store(report.ok ? kStateDone : kStateFailed, std::memory_order_release);
  if (!report.ok) {
    set_error(report.message);
    return map_status(report.status);
  }
  clear_error();
  return Status::ok;
}

Status generate_ticks(const char* path, std::int64_t rows, const TickGenParams* params) {
  if (path == nullptr || rows <= 0) {
    set_error("generate_ticks: invalid argument");
    return Status::invalid_argument;
  }
  xylovane::SyntheticTicksParams native{};
  if (params != nullptr) {
    native.start_price = params->start_price;
    native.micro_vol = params->micro_vol;
    native.mean_reversion = params->mean_reversion;
    native.spread_bps = params->spread_bps;
    native.base_trade_size = params->base_trade_size;
    native.tick_size = params->tick_size;
    native.start_ts_ns = params->start_ts_ns;
    native.bar_interval_ns = params->bar_interval_ns;
    native.ticks_per_bar = params->ticks_per_bar;
    native.threads = params->threads;
    native.seed = params->seed;
  }

  g_total.store(static_cast<std::uint64_t>(rows), std::memory_order_relaxed);
  g_processed.store(0, std::memory_order_relaxed);
  g_state.store(kStateRunning, std::memory_order_release);

  xylovane::GenReport report = xylovane::generate_ticks(path, static_cast<std::uint64_t>(rows), native,
                                              &g_processed);
  g_state.store(report.ok ? kStateDone : kStateFailed, std::memory_order_release);
  if (!report.ok) {
    set_error(report.message);
    return map_status(report.status);
  }
  clear_error();
  return Status::ok;
}

// -------------------------------------------------------------- progress --
void progress_reset(std::int64_t total) {
  g_processed.store(0, std::memory_order_relaxed);
  g_total.store(total > 0 ? static_cast<std::uint64_t>(total) : 0, std::memory_order_relaxed);
  g_state.store(kStateIdle, std::memory_order_release);
}

std::uint64_t progress_processed() {
  return g_processed.load(std::memory_order_relaxed);
}

std::uint64_t progress_total() { return g_total.load(std::memory_order_relaxed); }

std::int32_t progress_state() { return g_state.load(std::memory_order_acquire); }

double progress_fraction() {
  const std::uint64_t total = g_total.load(std::memory_order_relaxed);
  if (total == 0) return 0.0;
  const double processed = static_cast<double>(g_processed.load(std::memory_order_relaxed));
  const double fraction = processed / static_cast<double>(total);
  return fraction < 0.0 ? 0.0 : (fraction > 1.0 ? 1.0 : fraction);
}

// ------------------------------------------------------------ diagnostics --
const char* last_error_message() { return t_last_error.c_str(); }

#ifndef XYLOVANE_PROJECT_VERSION
#define XYLOVANE_PROJECT_VERSION "dev"  // set by CMake; see CMakeLists.txt
#endif

const char* bridge_version() {
  return "xylovane-bridge " XYLOVANE_PROJECT_VERSION " (format v1)";
}

}  // namespace xylovane_bridge
