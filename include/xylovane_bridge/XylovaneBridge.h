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

// ------------------------------------------------- backtest and sweeps ----
// Phase 6 surface. A single backtest is fast enough to run synchronously; a
// grid sweep is not, so it runs on its own thread with lock-free progress and a
// cancel flag the UI can hit at any time. Results are exposed as POD summaries
// plus raw pointers into memory the bridge owns, so SwiftUI/Metal can chart a
// curve without copying it.
//
// Lifetime: every pointer returned below stays valid until the next call that
// replaces it (backtest_run, sweep_start, or close_dataset for column views).
// Nothing here allocates on the caller's thread.

struct BacktestConfig {
  std::int32_t fast_period;   // EMA fast period, > 0
  std::int32_t slow_period;   // EMA slow period, > fast_period
  double allocation;          // fraction of equity deployed, (0, 1]
  double initial_cash;
  double slippage_bps;
  double taker_fee_bps;
  double maker_fee_bps;
  std::int32_t allow_short;   // 0 or 1
  std::int64_t latency_feed_ns;
  std::int64_t latency_order_ns;
  std::uint64_t seed;
};

// One flat struct instead of nesting xylovane::Metrics, because Swift imports
// plain structs far more comfortably than C++ aggregates with bools.
struct BacktestSummary {
  std::int32_t status;          // xylovane::RunStatus (0 = ok)
  std::int32_t annualised;      // 0/1
  std::int32_t valid;           // 0/1 (metrics need at least two samples)
  std::int32_t invariant_violations;
  double initial_equity;
  double final_equity;
  double final_position;
  double total_return;
  double cagr;
  double annualized_volatility;
  double sharpe;
  double sortino;
  double calmar;
  double max_drawdown;
  double win_rate;
  double profit_factor;
  double fees_paid;
  std::int64_t fills;
  std::int64_t closing_fills;
  std::int64_t orders_submitted;
  std::int64_t events;
  std::int64_t equity_samples;
  double p50_latency_ns;
  double p99_latency_ns;
  double wall_seconds;
};

struct ValidationSummary {
  std::int32_t valid;
  std::int32_t trials;
  std::int32_t paths;
  double sharpe_per_sample;
  double sharpe_annualized;
  double deflated_sharpe;
  double expected_max_sharpe;
  double drawdown_p50;
  double drawdown_p95;
  double drawdown_p99;
  double terminal_p05;
  double terminal_p50;
  double terminal_p95;
};

// Run one EMA-cross backtest over the open dataset. Blocking, expected to take
// milliseconds to a couple of seconds. Fills `out_summary`; the equity curve is
// then available through backtest_equity_curve.
XYLOVANE_BRIDGE_API Status backtest_run(const DatasetHandle* handle,
                                    const BacktestConfig* config,
                                    BacktestSummary* out_summary);
XYLOVANE_BRIDGE_API const double* backtest_equity_curve(std::int64_t* count_out);
XYLOVANE_BRIDGE_API const std::int64_t* backtest_equity_timestamps(std::int64_t* count_out);

// Statistical validation of the most recent backtest: deflated Sharpe (with
// `trials` = grid size searched) and a circular block bootstrap. Blocking;
// `mc_paths` is clamped to [1, 4096].
XYLOVANE_BRIDGE_API Status backtest_validate(std::int32_t mc_paths,
                                             std::int32_t block_size,
                                             std::int32_t trials,
                                             ValidationSummary* out_summary);

// --------------------------------------------------- strategy programs ----

// Mirror of xylovane::AstOp for the app's rule builder. The numbering is fixed
// by this enum: the engine's own enum is static_assert-checked against it in
// EngineBridge.cpp, so the two cannot drift apart silently.
enum class AstOperator : std::int32_t {
  constant = 0,
  price_open = 1,
  price_high = 2,
  price_low = 3,
  price_close = 4,
  price_volume = 5,
  ema = 6,
  sma = 7,
  stddev = 8,
  rsi = 9,
  atr = 10,
  boll_mid = 11,
  boll_upper = 12,
  boll_lower = 13,
  add = 14,
  sub = 15,
  mul = 16,
  div = 17,
  gt = 18,
  lt = 19,
  ge = 20,
  le = 21,
  eq = 22,
  cross_above = 23,
  cross_below = 24,
  logic_and = 25,
  logic_or = 26,
  logic_not = 27,
};

inline constexpr std::int32_t kAstMaxNodes = 64;
inline constexpr std::int32_t kAstRuleCount = 4;
inline constexpr std::int32_t kAstNoNode = -1;

struct AstNodeView {
  std::int32_t op;        // AstOperator
  std::int32_t lhs;       // node index or kAstNoNode
  std::int32_t rhs;       // node index or kAstNoNode
  std::int32_t period;    // indicator period, 0 for other operators
  double constant;        // value for AstOperator::constant
};

// A complete strategy: nodes in dependency order (every operand earlier than
// its user) plus the four rule entry points. The app builds exactly this and
// the engine copies it into a fixed 64-node program, so a UI slider change is
// one struct pass, not a re-parse.
struct AstProgramView {
  std::int32_t node_count;                 // 0..64
  std::int32_t rules[kAstRuleCount];       // entry node per AstRule, or -1
  AstNodeView nodes[kAstMaxNodes];
};

// Everything a program run needs except the periods the program itself names.
struct AstRunConfig {
  double allocation;      // (0, 1]
  double initial_cash;
  double slippage_bps;
  double taker_fee_bps;
  double maker_fee_bps;
  std::int32_t allow_short;   // 0 or 1
  std::int64_t latency_feed_ns;
  std::int64_t latency_order_ns;
  std::uint64_t seed;
};

// Run one AST program over the open dataset. Blocking. The run replaces the
// curve behind backtest_equity_curve() and the data behind backtest_validate(),
// so the dashboard can validate the strategy the user just built. An invalid
// program is refused with invalid_argument and a message naming the bad node.
XYLOVANE_BRIDGE_API Status ast_run(const DatasetHandle* handle,
                                   const AstRunConfig* config,
                                   const AstProgramView* program,
                                   BacktestSummary* out_summary);

// True when `program` would be accepted by ast_run, without running it.
XYLOVANE_BRIDGE_API bool ast_program_valid(const AstProgramView* program);

// Rails the UI needs to keep its builder honest: how many nodes an indicator
// series can occupy (the engine binds at most 12 columns), and whether an
// operator is a leaf, an indicator, a comparison or a logic gate.
XYLOVANE_BRIDGE_API std::int32_t ast_series_limit();
XYLOVANE_BRIDGE_API std::int32_t ast_operator_arity(std::int32_t op);  // 0,1,2 or -1
// The engine's fixed program size and its "no operand" marker, as functions
// because C++ `inline constexpr` values do not import into Swift.
XYLOVANE_BRIDGE_API std::int32_t ast_node_limit();
XYLOVANE_BRIDGE_API std::int32_t ast_no_node();

// Sweep results of the shared indicator cache, when the run used one.
XYLOVANE_BRIDGE_API std::int32_t sweep_used_indicator_cache();
XYLOVANE_BRIDGE_API std::int64_t sweep_cached_series();
XYLOVANE_BRIDGE_API std::int64_t sweep_cached_bytes();

struct SweepConfig {
  std::int32_t fast_first;
  std::int32_t fast_last;
  std::int32_t fast_step;
  std::int32_t slow_first;
  std::int32_t slow_last;
  std::int32_t slow_step;
  std::int32_t threads;       // 0 = hardware concurrency
  std::int32_t long_only;
  std::int32_t max_combinations;  // 0 = all
  double allocation;
  double initial_cash;
  double slippage_bps;
  double taker_fee_bps;
  double maker_fee_bps;
  std::int64_t latency_feed_ns;
  std::int64_t latency_order_ns;
  std::uint64_t seed;
  // 0 = compute indicator columns per combination (measured default, see
  // SweepSpec::cache_indicators), 1 = build one shared cache first.
  std::int32_t indicator_cache;
};

struct SweepEntry {
  std::int32_t fast;
  std::int32_t slow;
  std::int32_t status;       // xylovane::RunStatus
  std::int32_t skipped;
  std::int32_t cancelled;
  std::int64_t fills;
  double sharpe;
  double total_return;
  double max_drawdown;
  double stability;
  double deflated_sharpe;    // filled for the best entry only, else 0
};

// Start a grid sweep on a worker thread. Returns invalid_argument when another
// sweep is already running. Completion (any of done/failed/cancelled) sets the
// state; results stay readable until the next sweep_start.
XYLOVANE_BRIDGE_API Status sweep_start(const DatasetHandle* handle,
                                   const SweepConfig* config);
XYLOVANE_BRIDGE_API void sweep_cancel();
XYLOVANE_BRIDGE_API std::int32_t sweep_state();     // 0 idle 1 running 2 done 3 failed 4 cancelled
XYLOVANE_BRIDGE_API std::uint64_t sweep_done();
XYLOVANE_BRIDGE_API std::uint64_t sweep_total();
XYLOVANE_BRIDGE_API double sweep_fraction();
XYLOVANE_BRIDGE_API std::int64_t sweep_result_count();
XYLOVANE_BRIDGE_API std::int32_t sweep_best_index();  // -1 when there is none
XYLOVANE_BRIDGE_API bool sweep_entry_at(std::int64_t index, SweepEntry* out_entry);
XYLOVANE_BRIDGE_API const char* sweep_error();

// Zero-copy equity curve of the best parameter pair, run once more after the
// sweep into a buffer the bridge keeps. Empty until the sweep finishes.
XYLOVANE_BRIDGE_API const double* sweep_best_equity_curve(std::int64_t* count_out);

// ------------------------------------------------------------ diagnostics --
XYLOVANE_BRIDGE_API const char* last_error_message();
XYLOVANE_BRIDGE_API const char* bridge_version();

}  // namespace xylovane_bridge
