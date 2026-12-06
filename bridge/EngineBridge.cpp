// Implementation of the Swift-facing boundary. All C++ types stay behind
// opaque handles; nothing here is templated or allocates in a column access.
#include "xylovane_bridge/XylovaneBridge.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "xylovane/data_store.hpp"
#include "xylovane/platform.hpp"
#include "xylovane/strategy_ast.hpp"
#include "xylovane/sweep.hpp"
#include "xylovane/synthetic.hpp"
#include "xylovane/thread_pool.hpp"
#include "xylovane/validation.hpp"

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

// ------------------------------------------------- backtest and sweeps ----
namespace {

// One job at a time in each category, mirroring the generation pattern: the UI
// is a single viewer, and a second concurrent sweep would only fight for the
// same arena memory.
struct LastBacktest {
  std::unique_ptr<xylovane::ArenaAllocator> arena;
  xylovane::BacktestResult result;
  xylovane::AstProgram program;
  double* scratch = nullptr;              // validation returns
  std::size_t scratch_capacity = 0;
};

LastBacktest g_backtest;

struct SweepJob {
  std::thread thread;
  std::atomic<std::int32_t> state{0};     // kStateIdle/Running/Done/Failed + 4 cancelled
  std::atomic<std::uint64_t> done{0};
  std::atomic<std::uint64_t> total{0};
  std::atomic<bool> cancel{false};
  std::atomic<xylovane::ThreadPool*> pool{nullptr};

  std::vector<xylovane::SweepPoint> points;
  xylovane::SweepSpec spec;
  xylovane::SweepReport report;
  std::vector<double> scratch;
  std::unique_ptr<xylovane::ArenaAllocator> curve_arena;
  std::span<const double> best_curve{};
  double best_deflated_sharpe = 0.0;
  std::string error;
};

SweepJob g_sweep;
constexpr std::int32_t kStateCancelled = 4;

// Join a finished sweep before the process unloads the library. Declared after
// g_sweep so it is destroyed first.
struct SweepJoiner {
  ~SweepJoiner() {
    if (g_sweep.thread.joinable()) {
      g_sweep.cancel.store(true);
      if (auto* pool = g_sweep.pool.load()) pool->request_cancel();
      g_sweep.thread.join();
    }
  }
} g_sweep_joiner;

xylovane::ExecutionConfig execution_from(const double initial_cash,
                                         const double slippage_bps,
                                         const double taker_fee_bps,
                                         const double maker_fee_bps,
                                         const std::int64_t feed_ns,
                                         const std::int64_t order_ns,
                                         const std::uint64_t seed) {
  xylovane::ExecutionConfig config;
  config.portfolio.initial_cash = initial_cash;
  config.slippage_bps = slippage_bps;
  config.taker_fee_bps = taker_fee_bps;
  config.maker_fee_bps = maker_fee_bps;
  config.feed_latency_ns = feed_ns;
  config.order_latency_ns = order_ns;
  config.latency_seed = seed;
  return config;
}

void fill_summary(const xylovane::BacktestResult& result,
                  BacktestSummary* out) {
  const xylovane::Metrics& m = result.metrics;
  out->status = static_cast<std::int32_t>(result.status);
  out->annualised = m.annualised ? 1 : 0;
  out->valid = m.valid ? 1 : 0;
  out->invariant_violations = static_cast<std::int32_t>(result.invariant_violations);
  out->initial_equity = m.initial_equity;
  out->final_equity = m.final_equity;
  out->final_position = result.final_position;
  out->total_return = m.total_return;
  out->cagr = m.cagr;
  out->annualized_volatility = m.annualized_volatility;
  out->sharpe = m.sharpe;
  out->sortino = m.sortino;
  out->calmar = m.calmar;
  out->max_drawdown = m.max_drawdown;
  out->win_rate = m.win_rate;
  out->profit_factor = m.profit_factor;
  out->fees_paid = m.fees_paid;
  out->fills = static_cast<std::int64_t>(m.fills);
  out->closing_fills = static_cast<std::int64_t>(m.closing_fills);
  out->orders_submitted = static_cast<std::int64_t>(result.orders_submitted);
  out->events = static_cast<std::int64_t>(result.events);
  out->equity_samples = static_cast<std::int64_t>(result.equity_curve.size());
  out->p50_latency_ns = result.latency.p50_ns;
  out->p99_latency_ns = result.latency.p99_ns;
  out->wall_seconds = result.wall_seconds;
}

}  // namespace

Status backtest_run(const DatasetHandle* handle, const BacktestConfig* config,
                    BacktestSummary* out_summary) {
  clear_error();
  auto* impl = impl_of(handle);
  if (impl == nullptr || !impl->dataset || config == nullptr ||
      out_summary == nullptr) {
    set_error("backtest_run: invalid argument");
    return Status::invalid_argument;
  }
  if (config->fast_period <= 0 || config->slow_period <= config->fast_period) {
    set_error("backtest_run: need 0 < fast_period < slow_period");
    return Status::invalid_argument;
  }
  if (!(config->allocation > 0.0 && config->allocation <= 1.0)) {
    set_error("backtest_run: allocation must be in (0, 1]");
    return Status::invalid_argument;
  }

  const xylovane::MappedDataset& dataset = *impl->dataset;
  const std::uint64_t rows = dataset.rows();
  const xylovane::ExecutionConfig execution = execution_from(
      config->initial_cash, config->slippage_bps, config->taker_fee_bps,
      config->maker_fee_bps, config->latency_feed_ns, config->latency_order_ns,
      config->seed);

  // One arena for the run, kept as a member so the curve pointer stays valid
  // for the UI until the next run replaces it.
  const std::size_t bytes = xylovane::execution_arena_bytes(rows, execution);
  if (!g_backtest.arena || g_backtest.arena->capacity() < bytes) {
    g_backtest.arena = std::make_unique<xylovane::ArenaAllocator>(bytes);
  }
  if (!g_backtest.arena->valid()) {
    set_error("backtest_run: out of memory for the run arena");
    return Status::unsupported;
  }

  g_backtest.program = xylovane::make_ema_cross_program(
      static_cast<std::uint16_t>(config->fast_period),
      static_cast<std::uint16_t>(config->slow_period));
  xylovane::AstStrategyConfig strategy_config;
  strategy_config.allocation = config->allocation;
  strategy_config.allow_short = config->allow_short != 0;
  xylovane::AstStrategy strategy(g_backtest.program, strategy_config);

  g_backtest.result = xylovane::run_bars_in_arena(dataset, strategy, execution,
                                                  *g_backtest.arena);
  fill_summary(g_backtest.result, out_summary);
  return Status::ok;
}

// --------------------------------------------------------- programs -------

// The bridge publishes its own operator numbering so Swift never has to guess
// an engine enum value. These asserts are the contract: if someone inserts an
// operator in the engine, this file stops compiling instead of the app
// silently building a different strategy than the one on screen.
static_assert(static_cast<std::int32_t>(xylovane::AstOp::constant) ==
                  static_cast<std::int32_t>(AstOperator::constant),
              "AstOperator mirror is out of date with xylovane::AstOp");
static_assert(static_cast<std::int32_t>(xylovane::AstOp::price_close) ==
                  static_cast<std::int32_t>(AstOperator::price_close),
              "AstOperator mirror is out of date with xylovane::AstOp");
static_assert(static_cast<std::int32_t>(xylovane::AstOp::boll_lower) ==
                  static_cast<std::int32_t>(AstOperator::boll_lower),
              "AstOperator mirror is out of date with xylovane::AstOp");
static_assert(static_cast<std::int32_t>(xylovane::AstOp::logic_not) ==
                  static_cast<std::int32_t>(AstOperator::logic_not),
              "AstOperator mirror is out of date with xylovane::AstOp");
static_assert(xylovane::kMaxAstNodes == static_cast<std::size_t>(kAstMaxNodes),
              "node limit mirror is out of date");
static_assert(xylovane::kAstRuleCount == static_cast<std::size_t>(kAstRuleCount),
              "rule count mirror is out of date");

namespace {

// Copy the caller's view into the engine's fixed-size program. Returns false
// and sets the error when a node or rule index is out of range: an app bug in
// the builder must not become a silently different strategy.
bool copy_program(const AstProgramView& view, xylovane::AstProgram& out) {
  if (view.node_count < 0 || view.node_count > kAstMaxNodes) {
    set_error("ast_run: node_count out of range");
    return false;
  }
  out = xylovane::AstProgram{};
  for (std::int32_t i = 0; i < view.node_count; ++i) {
    const AstNodeView& node = view.nodes[i];
    if (node.op < 0 ||
        node.op > static_cast<std::int32_t>(AstOperator::logic_not)) {
      set_error("ast_run: unknown operator");
      return false;
    }
    // Operands must point backwards: a forward or self reference is a cycle,
    // and the single-pass evaluator has no way to wait for it.
    const bool lhs_ok =
        node.lhs == kAstNoNode || (node.lhs >= 0 && node.lhs < i);
    const bool rhs_ok =
        node.rhs == kAstNoNode || (node.rhs >= 0 && node.rhs < i);
    if (!lhs_ok || !rhs_ok) {
      set_error("ast_run: operand must reference an earlier node");
      return false;
    }
    xylovane::AstNode& target = out.nodes[static_cast<std::size_t>(i)];
    target.op = static_cast<xylovane::AstOp>(node.op);
    target.lhs = node.lhs == kAstNoNode
                     ? xylovane::kAstInvalid
                     : static_cast<std::uint8_t>(node.lhs);
    target.rhs = node.rhs == kAstNoNode
                     ? xylovane::kAstInvalid
                     : static_cast<std::uint8_t>(node.rhs);
    if (node.period < 0 || node.period > 0xFFFF) {
      set_error("ast_run: period out of range");
      return false;
    }
    target.period = static_cast<std::uint16_t>(node.period);
    target.constant = node.constant;
  }
  out.count = static_cast<std::uint8_t>(view.node_count);
  for (std::int32_t slot = 0; slot < kAstRuleCount; ++slot) {
    const std::int32_t entry = view.rules[slot];
    if (entry == kAstNoNode) continue;
    if (entry < 0 || entry >= view.node_count) {
      set_error("ast_run: rule points outside the program");
      return false;
    }
    out.rules[static_cast<std::size_t>(slot)] = static_cast<std::uint8_t>(entry);
  }
  if (!out.valid()) {
    set_error("ast_run: program is not well formed");
    return false;
  }
  return true;
}

}  // namespace

bool ast_program_valid(const AstProgramView* program) {
  if (program == nullptr) return false;
  xylovane::AstProgram converted;
  return copy_program(*program, converted);
}

std::int32_t ast_series_limit() {
  return static_cast<std::int32_t>(xylovane::kMaxAstSeries);
}

std::int32_t ast_node_limit() {
  return static_cast<std::int32_t>(xylovane::kMaxAstNodes);
}

std::int32_t ast_no_node() {
  // The wire value is kAstNoNode (-1): a view is a description, not the
  // engine's byte encoding, and the copy step translates -1 into the engine's
  // own kAstInvalid marker. Returning kAstInvalid here would make every Swift
  // program fail validation, which is exactly what the tests caught.
  return static_cast<std::int32_t>(kAstNoNode);
}

std::int32_t ast_operator_arity(std::int32_t op) {
  if (op < 0 || op > static_cast<std::int32_t>(AstOperator::logic_not)) return -1;
  const auto engine_op = static_cast<xylovane::AstOp>(op);
  if (engine_op == xylovane::AstOp::constant ||
      engine_op == xylovane::AstOp::price_open ||
      engine_op == xylovane::AstOp::price_high ||
      engine_op == xylovane::AstOp::price_low ||
      engine_op == xylovane::AstOp::price_close ||
      engine_op == xylovane::AstOp::price_volume ||
      xylovane::is_indicator(engine_op)) {
    return 0;
  }
  if (engine_op == xylovane::AstOp::logic_not) return 1;
  // Everything else - arithmetic, comparisons, crosses, and/or - is binary.
  // That is right even for cross rules: a cross is edge-triggered inside the
  // evaluator but still compared against the same operands as a plain gt.
  return 2;
}

Status ast_run(const DatasetHandle* handle, const AstRunConfig* config,
               const AstProgramView* program, BacktestSummary* out_summary) {
  clear_error();
  auto* impl = impl_of(handle);
  if (impl == nullptr || !impl->dataset || config == nullptr ||
      program == nullptr || out_summary == nullptr) {
    set_error("ast_run: invalid argument");
    return Status::invalid_argument;
  }
  if (!(config->allocation > 0.0 && config->allocation <= 1.0)) {
    set_error("ast_run: allocation must be in (0, 1]");
    return Status::invalid_argument;
  }

  xylovane::AstProgram converted;
  if (!copy_program(*program, converted)) return Status::invalid_argument;

  const xylovane::MappedDataset& dataset = *impl->dataset;
  const std::uint64_t rows = dataset.rows();
  const xylovane::ExecutionConfig execution = execution_from(
      config->initial_cash, config->slippage_bps, config->taker_fee_bps,
      config->maker_fee_bps, config->latency_feed_ns, config->latency_order_ns,
      config->seed);

  // Same arena policy as backtest_run: sized for the dataset, grown in place,
  // kept alive so the curve pointer the UI is charting stays valid.
  const std::size_t bytes = xylovane::execution_arena_bytes(rows, execution);
  if (!g_backtest.arena || g_backtest.arena->capacity() < bytes) {
    g_backtest.arena = std::make_unique<xylovane::ArenaAllocator>(bytes);
  }
  if (!g_backtest.arena->valid()) {
    set_error("ast_run: out of memory for the run arena");
    return Status::unsupported;
  }

  g_backtest.program = converted;
  xylovane::AstStrategyConfig strategy_config;
  strategy_config.allocation = config->allocation;
  strategy_config.allow_short = config->allow_short != 0;
  xylovane::AstStrategy strategy(converted, strategy_config);

  g_backtest.result = xylovane::run_bars_in_arena(dataset, strategy, execution,
                                                  *g_backtest.arena);
  fill_summary(g_backtest.result, out_summary);
  // A strategy whose indicators could not be built reports unknown_schema and
  // no trades rather than an empty equity curve with status ok.
  if (out_summary->status != static_cast<std::int32_t>(xylovane::RunStatus::ok)) {
    set_error("ast_run: the run did not complete (indicator or column failure)");
    return Status::unsupported;
  }
  return Status::ok;
}

const double* backtest_equity_curve(std::int64_t* count_out) {
  if (count_out != nullptr) {
    *count_out = static_cast<std::int64_t>(g_backtest.result.equity_curve.size());
  }
  return g_backtest.result.equity_curve.data();
}

const std::int64_t* backtest_equity_timestamps(std::int64_t* count_out) {
  if (count_out != nullptr) {
    *count_out = static_cast<std::int64_t>(g_backtest.result.equity_timestamps.size());
  }
  return g_backtest.result.equity_timestamps.data();
}

Status backtest_validate(std::int32_t mc_paths, std::int32_t block_size,
                         std::int32_t trials, ValidationSummary* out_summary) {
  clear_error();
  if (out_summary == nullptr) {
    set_error("backtest_validate: null summary");
    return Status::invalid_argument;
  }
  const std::span<const double> curve = g_backtest.result.equity_curve;
  const std::span<const std::int64_t> stamps = g_backtest.result.equity_timestamps;
  if (curve.empty() || curve.size() != stamps.size()) {
    set_error("backtest_validate: run a backtest first");
    return Status::empty;
  }
  if (g_backtest.scratch_capacity < curve.size()) {
    g_backtest.scratch = new double[curve.size()];
    g_backtest.scratch_capacity = curve.size();
  }

  xylovane::ValidationConfig config;
  config.monte_carlo_paths = static_cast<std::uint32_t>(
      mc_paths < 1 ? 1 : (mc_paths > 4096 ? 4096 : mc_paths));
  config.block_size = static_cast<std::uint32_t>(block_size < 1 ? 1 : block_size);
  config.trials = static_cast<std::uint32_t>(trials < 1 ? 1 : trials);

  const xylovane::ValidationReport report = xylovane::validate_curve(
      curve, stamps, std::span<double>(g_backtest.scratch, curve.size()), config);

  out_summary->valid = report.valid ? 1 : 0;
  out_summary->trials = static_cast<std::int32_t>(report.trials);
  out_summary->paths = static_cast<std::int32_t>(report.paths);
  out_summary->sharpe_per_sample = report.sharpe_per_sample;
  out_summary->sharpe_annualized = report.sharpe_annualized;
  out_summary->deflated_sharpe = report.deflated_sharpe;
  out_summary->expected_max_sharpe = report.expected_max_sharpe;
  out_summary->drawdown_p50 = report.drawdown_p50;
  out_summary->drawdown_p95 = report.drawdown_p95;
  out_summary->drawdown_p99 = report.drawdown_p99;
  out_summary->terminal_p05 = report.terminal_p05;
  out_summary->terminal_p50 = report.terminal_p50;
  out_summary->terminal_p95 = report.terminal_p95;
  return Status::ok;
}

namespace {

// Body of the sweep thread. Everything it writes is owned by g_sweep and
// published before the state flips, so a poller that sees "done" also sees the
// results (release store here, acquire load in sweep_state).
void sweep_body(const xylovane::MappedDataset* dataset, std::uint32_t threads) {
  xylovane::ThreadPool pool(threads);
  g_sweep.pool.store(&pool);

  xylovane::SweepSpec spec = g_sweep.spec;
  // The UI's progress counter is the sweep's completion counter: the pool lanes
  // increment it once per finished combination.
  spec.progress_done = &g_sweep.done;

  try {
    g_sweep.report = xylovane::run_sweep(
        *dataset, pool, spec,
        std::span<xylovane::SweepPoint>(g_sweep.points.data(), g_sweep.points.size()));
  } catch (...) {
    g_sweep.error = "sweep raised an exception";
    g_sweep.pool.store(nullptr);
    g_sweep.state.store(kStateFailed, std::memory_order_release);
    return;
  }
  g_sweep.pool.store(nullptr);

  if (pool.cancel_requested() || g_sweep.cancel.load()) {
    g_sweep.state.store(kStateCancelled, std::memory_order_release);
    return;
  }
  if (!g_sweep.report.has_best) {
    g_sweep.state.store(kStateDone, std::memory_order_release);
    return;
  }

  // Run the winner once more into an arena the bridge keeps, so the UI can
  // chart the best curve without the sweep having copied every one of them.
  const xylovane::SweepPoint& best = g_sweep.points[g_sweep.report.best];
  const std::size_t bytes =
      xylovane::execution_arena_bytes(dataset->rows(), g_sweep.spec.execution);
  g_sweep.curve_arena = std::make_unique<xylovane::ArenaAllocator>(bytes);
  if (g_sweep.curve_arena->valid()) {
    xylovane::AstProgram program = xylovane::make_ema_cross_program(
        static_cast<std::uint16_t>(best.fast),
        static_cast<std::uint16_t>(best.slow));
    xylovane::AstStrategyConfig config = g_sweep.spec.strategy;
    xylovane::AstStrategy strategy(program, config);
    const xylovane::BacktestResult result = xylovane::run_bars_in_arena(
        *dataset, strategy, g_sweep.spec.execution, *g_sweep.curve_arena);
    g_sweep.best_curve = result.equity_curve;
    if (!result.equity_curve.empty()) {
      // Deflate the winning Sharpe by the number of combinations searched: the
      // only honest way to present "best of a grid".
      g_sweep.scratch.assign(result.equity_curve.size(), 0.0);
      xylovane::ValidationConfig validation;
      validation.trials = static_cast<std::uint32_t>(g_sweep.report.completed);
      const xylovane::ValidationReport report = xylovane::validate_curve(
          result.equity_curve, result.equity_timestamps,
          std::span<double>(g_sweep.scratch.data(), g_sweep.scratch.size()),
          validation);
      g_sweep.best_deflated_sharpe = report.deflated_sharpe;
    }
  }
  g_sweep.state.store(kStateDone, std::memory_order_release);
}

}  // namespace

Status sweep_start(const DatasetHandle* handle, const SweepConfig* config) {
  clear_error();
  auto* impl = impl_of(handle);
  if (impl == nullptr || !impl->dataset || config == nullptr) {
    set_error("sweep_start: invalid argument");
    return Status::invalid_argument;
  }
  if (g_sweep.state.load() == kStateRunning) {
    set_error("sweep_start: a sweep is already running");
    return Status::invalid_argument;
  }
  if (g_sweep.thread.joinable()) g_sweep.thread.join();

  xylovane::SweepSpec spec;
  spec.fast = {
      static_cast<std::uint32_t>(config->fast_first < 1 ? 1 : config->fast_first),
      static_cast<std::uint32_t>(config->fast_last < 1 ? 1 : config->fast_last),
      static_cast<std::uint32_t>(config->fast_step < 1 ? 1 : config->fast_step)};
  spec.slow = {
      static_cast<std::uint32_t>(config->slow_first < 1 ? 1 : config->slow_first),
      static_cast<std::uint32_t>(config->slow_last < 1 ? 1 : config->slow_last),
      static_cast<std::uint32_t>(config->slow_step < 1 ? 1 : config->slow_step)};
  spec.long_only = config->long_only != 0;
  spec.max_combinations = config->max_combinations < 0
                              ? 0
                              : static_cast<std::uint64_t>(config->max_combinations);
  spec.strategy.allocation = config->allocation;
  spec.strategy.allow_short = config->long_only == 0;
  spec.cache_indicators = config->indicator_cache != 0;
  spec.execution = execution_from(config->initial_cash, config->slippage_bps,
                                  config->taker_fee_bps, config->maker_fee_bps,
                                  config->latency_feed_ns, config->latency_order_ns,
                                  config->seed);

  const std::uint64_t cells = spec.fast.count() * spec.slow.count();
  if (cells == 0) {
    set_error("sweep_start: empty grid");
    return Status::invalid_argument;
  }

  g_sweep.points.assign(static_cast<std::size_t>(cells), xylovane::SweepPoint{});
  g_sweep.spec = spec;
  g_sweep.report = xylovane::SweepReport{};
  g_sweep.best_curve = {};
  g_sweep.best_deflated_sharpe = 0.0;
  g_sweep.scratch.clear();
  g_sweep.error.clear();
  g_sweep.done.store(0, std::memory_order_relaxed);
  g_sweep.total.store(cells, std::memory_order_relaxed);
  g_sweep.cancel.store(false, std::memory_order_relaxed);
  g_sweep.state.store(kStateRunning, std::memory_order_release);

  const std::uint32_t threads =
      config->threads <= 0 ? xylovane::ThreadPool::default_thread_count()
                           : static_cast<std::uint32_t>(config->threads);
  const xylovane::MappedDataset* dataset = impl->dataset.get();
  g_sweep.thread = std::thread([dataset, threads]() { sweep_body(dataset, threads); });
  return Status::ok;
}

void sweep_cancel() {
  g_sweep.cancel.store(true, std::memory_order_release);
  if (auto* pool = g_sweep.pool.load(std::memory_order_acquire)) {
    pool->request_cancel();
  }
}

std::int32_t sweep_state() { return g_sweep.state.load(std::memory_order_acquire); }
std::uint64_t sweep_done() { return g_sweep.done.load(std::memory_order_relaxed); }
std::uint64_t sweep_total() { return g_sweep.total.load(std::memory_order_relaxed); }

double sweep_fraction() {
  const std::uint64_t total = g_sweep.total.load(std::memory_order_relaxed);
  if (total == 0) return 0.0;
  const double fraction =
      static_cast<double>(g_sweep.done.load(std::memory_order_relaxed)) /
      static_cast<double>(total);
  return fraction < 0.0 ? 0.0 : (fraction > 1.0 ? 1.0 : fraction);
}

std::int64_t sweep_result_count() {
  return static_cast<std::int64_t>(g_sweep.points.size());
}

std::int32_t sweep_best_index() {
  return g_sweep.report.has_best ? static_cast<std::int32_t>(g_sweep.report.best) : -1;
}

bool sweep_entry_at(std::int64_t index, SweepEntry* out_entry) {
  if (out_entry == nullptr || index < 0 ||
      static_cast<std::size_t>(index) >= g_sweep.points.size()) {
    return false;
  }
  const xylovane::SweepPoint& point = g_sweep.points[static_cast<std::size_t>(index)];
  out_entry->fast = static_cast<std::int32_t>(point.fast);
  out_entry->slow = static_cast<std::int32_t>(point.slow);
  out_entry->status = static_cast<std::int32_t>(point.status);
  out_entry->skipped = point.skipped ? 1 : 0;
  out_entry->cancelled = point.cancelled ? 1 : 0;
  out_entry->fills = static_cast<std::int64_t>(point.metrics.fills);
  out_entry->sharpe = point.metrics.sharpe;
  out_entry->total_return = point.metrics.total_return;
  out_entry->max_drawdown = point.metrics.max_drawdown;
  out_entry->stability = point.stability;
  out_entry->deflated_sharpe =
      static_cast<std::int32_t>(index) == sweep_best_index() ? g_sweep.best_deflated_sharpe
                                                             : 0.0;
  return true;
}

const char* sweep_error() {
  return g_sweep.error.empty() ? "" : g_sweep.error.c_str();
}

const double* sweep_best_equity_curve(std::int64_t* count_out) {
  if (count_out != nullptr) {
    *count_out = static_cast<std::int64_t>(g_sweep.best_curve.size());
  }
  return g_sweep.best_curve.data();
}

std::int32_t sweep_used_indicator_cache() {
  return g_sweep.report.used_cache ? 1 : 0;
}

std::int64_t sweep_cached_series() {
  return static_cast<std::int64_t>(g_sweep.report.cached_series);
}

std::int64_t sweep_cached_bytes() {
  return static_cast<std::int64_t>(g_sweep.report.cached_bytes);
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
