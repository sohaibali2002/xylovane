// Backtest event model, strategy interface and the two run loops.
//
// The split of work is deliberate:
//
//   ExecutionEngine (src/engine.cpp) owns everything that must be identical
//   between strategies — the pending-order latency queue, matching against the
//   L1 book, fees, slippage, portfolio accounting and latency samples. It has
//   no virtual functions and its hot path is a handful of branches on POD.
//
//   run_bars<Strategy> / run_ticks<Strategy> (this header) are compile-time
//   loops over the mapped columns. The strategy arrives as a reference to a
//   concrete type (CRTP, not virtual): the compiler inlines on_event into the
//   loop, so there is no indirect call per bar or tick.
//
// Time model. Two clocks exist and they are documented so nobody mistakes one
// for the other:
//
//   exchange clock  ev.ts_ns, exactly the timestamp in the dataset.
//   engine clock    exchange clock + feed_latency_ns, stamped on every fill,
//                   latency sample and equity sample.
//
// Feed latency is constant in this model, so it shifts all engine timestamps
// equally and cancels out of relative fill timing. It is modelled because the
// reported numbers are engine-time numbers. Order latency is what actually
// delays execution: an order submitted at engine time T becomes executable at
// the first event whose engine time is >= T + order_latency_ns (+ optional
// deterministic jitter). Nothing sleeps; a run is reproducible bit for bit.
#pragma once

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>

#include "xylovane/data_store.hpp"
#include "xylovane/memory.hpp"
#include "xylovane/order_book.hpp"
#include "xylovane/portfolio.hpp"

namespace xylovane {

enum class RunMode : std::uint8_t { bars = 0, ticks = 1 };

// A contiguous slice of a dataset, in rows. `end == 0` means "to the end", so
// the default value runs everything. Walk-forward uses this to run one window
// at a time without copying a single price.
struct RunRange {
  std::uint64_t begin = 0;
  std::uint64_t end = 0;  // exclusive; 0 = dataset end

  [[nodiscard]] constexpr std::uint64_t resolve(std::uint64_t rows) const noexcept {
    const std::uint64_t last = end == 0 ? rows : (end < rows ? end : rows);
    return last;
  }
};

// Event delivered to the strategy. One flat POD so the loop touches a single
// cache line per bar/tick.
struct MarketEvent {
  std::int64_t ts_ns = 0;  // exchange timestamp
  double price = 0.0;      // trade print / bar close
  double open = 0.0;       // bars only (equals price for ticks)
  double high = 0.0;
  double low = 0.0;
  double volume = 0.0;
  double quote_price = 0.0;  // ticks only: level price of a quote update
  double quote_size = 0.0;   // ticks only: resting size at that level
  std::int8_t side = 0;      // ticks: aggressor (+1 buy, -1 sell); bars: 0
  std::uint8_t kind = 0;     // 0 bar, 1 trade tick, 2 quote tick
  std::uint64_t index = 0;   // row index in the dataset
};

struct ExecutionConfig {
  PortfolioConfig portfolio{};

  // Simulated nanoseconds. Defaults are Ethernet-scale: 20 µs of feed delay
  // and 50 µs from decision to a live order.
  std::int64_t feed_latency_ns = 20'000;
  std::int64_t order_latency_ns = 50'000;

  // Deterministic jitter added to each order's latency, uniform in
  // [0, latency_jitter_ns], drawn from a xoshiro stream seeded by
  // latency_seed. Zero (the default) gives every order the same latency; turn
  // it on to exercise the p99/p99.9 tail of the latency report.
  std::int64_t latency_jitter_ns = 0;
  std::uint64_t latency_seed = 0x9E3779B97F4A7C15ull;

  double slippage_bps = 0.0;   // adverse price move applied to taker fills
  double taker_fee_bps = 0.0;  // charged on aggressive fills
  double maker_fee_bps = 0.0;  // charged on fills of previously resting orders

  // Bounded resources. Orders that cannot be queued are rejected, never
  // silently dropped.
  std::size_t max_resting_orders = 256;   // hard cap: kMaxRestingOrders
  std::size_t latency_sample_capacity = 1u << 18;
  std::size_t order_slots = 4096;         // must be a power of two

  // Scratch arena for strategy indicators and the equity curve. 0 derives a
  // size from the event count (see run_bars / run_ticks).
  std::size_t arena_bytes = 0;
};

struct LatencyStats {
  std::uint64_t samples = 0;
  std::uint64_t overflow = 0;  // fills that could not be recorded
  double mean_ns = 0.0;
  double p50_ns = 0.0;
  double p99_ns = 0.0;
  double p999_ns = 0.0;
  double max_ns = 0.0;
};

// Why a run stopped. Every failure is reported, never papered over.
enum class RunStatus : std::uint8_t {
  ok = 0,
  empty_dataset = 1,
  unknown_schema = 2,
  out_of_memory = 3,
  invalid_config = 4,
  invariants_violated = 5,
};

[[nodiscard]] const char* run_status_message(RunStatus status) noexcept;

struct BacktestResult {
  RunStatus status = RunStatus::ok;
  RunMode mode = RunMode::bars;

  Metrics metrics{};
  LatencyStats latency{};

  std::uint64_t events = 0;
  std::uint64_t orders_submitted = 0;
  std::uint64_t orders_filled = 0;
  std::uint64_t orders_rejected = 0;
  std::uint64_t orders_cancelled = 0;
  std::uint64_t fills = 0;
  std::uint64_t partial_fills = 0;

  double initial_equity = 0.0;
  double final_equity = 0.0;
  double fees_paid = 0.0;
  double final_position = 0.0;      // signed, as left by the last fill
  double final_average_cost = 0.0;
  double last_price = 0.0;          // mark used for the final equity

  double wall_seconds = 0.0;
  double events_per_second = 0.0;

  // The marked equity curve and its engine-clock timestamps, one entry per
  // event in the run. These point into the run's arena, which is why they are
  // only filled for a run that used a caller-supplied arena
  // (run_bars_in_arena) - a curve owned by a completed local run would dangle.
  // A sweep keeps one arena per worker alive, so validation can read the curve
  // without copying it.
  std::span<const double> equity_curve{};
  std::span<const std::int64_t> equity_timestamps{};
  std::uint64_t range_begin = 0;  // first row of the run, for windowed runs
  std::uint64_t range_end = 0;    // one past the last row

  // Any breach of the execution invariants (a fill earlier than the order's
  // arrival time, a non-positive fill size, a fill through its limit price).
  // A run that reports anything but 0 here is a bug, not a market outcome.
  std::uint64_t invariant_violations = 0;

  [[nodiscard]] bool ok() const noexcept { return status == RunStatus::ok; }
};

class ExecutionEngine;

// What a strategy is handed. Everything it can do to the world goes through
// here; `now_ns()` is the engine clock of the event being processed, and an
// order submitted now becomes executable at now + order_latency.
class StrategyContext {
 public:
  StrategyContext(const MappedDataset& dataset, ArenaAllocator& scratch,
                  ExecutionEngine& engine, RunMode mode) noexcept;

  [[nodiscard]] const MappedDataset& dataset() const noexcept { return dataset_; }
  [[nodiscard]] ArenaAllocator& scratch() noexcept { return arena_; }
  [[nodiscard]] RunMode mode() const noexcept { return mode_; }
  [[nodiscard]] std::int64_t now_ns() const noexcept { return now_ns_; }

  // Called by the run loop only, so the strategy's orders are stamped with
  // the engine clock of the event it is reacting to.
  void advance_to(std::int64_t engine_ts_ns) noexcept { now_ns_ = engine_ts_ns; }

  // Returns the order id, or 0 when the order was rejected (bad quantity,
  // queue full).
  std::uint64_t submit(const OrderRequest& request) noexcept;

  [[nodiscard]] const Portfolio& portfolio() const noexcept;
  [[nodiscard]] double position() const noexcept;
  [[nodiscard]] double equity() const noexcept;
  [[nodiscard]] double cash() const noexcept;
  [[nodiscard]] std::uint64_t orders_submitted() const noexcept;

 private:
  const MappedDataset& dataset_;
  ArenaAllocator& arena_;
  ExecutionEngine& engine_;
  RunMode mode_;
  std::int64_t now_ns_ = 0;
};

template <class S>
concept StrategyConcept = requires(S& strategy, StrategyContext& context,
                                   const MarketEvent& event) {
  { strategy.on_start(context) } -> std::same_as<void>;
  { strategy.on_event(event, context) } -> std::same_as<void>;
  { strategy.on_finish(context) } -> std::same_as<void>;
};

// The execution core. Construct once per run; it holds every buffer the run
// needs and allocates nothing afterwards.
class ExecutionEngine {
 public:
  static constexpr std::size_t kPendingCapacity = 4096;
  static constexpr std::size_t kMaxRestingOrders = 1024;
  static constexpr std::size_t kMaxLatencySamples = std::size_t{1} << 22;

  ExecutionEngine(const ExecutionConfig& config, RunMode mode,
                  std::span<double> equity_curve,
                  std::span<std::int64_t> timestamps,
                  std::span<OrderState> order_states,
                  std::span<std::uint64_t> latency_samples) noexcept;

  // False when the configuration or the supplied buffers are unusable; the
  // constructor never throws.
  [[nodiscard]] bool valid() const noexcept { return valid_; }

  // Queue an order for arrival at `now_ns + order_latency_ns`. Returns 0 and
  // bumps orders_rejected() when it cannot be accepted.
  std::uint64_t submit(const OrderRequest& request, std::int64_t now_ns) noexcept;

  // Process one market event on the engine clock: update the book, fill
  // resting orders, release arrived ones, then send results to the portfolio.
  void on_event(const MarketEvent& event, std::int64_t engine_ts_ns) noexcept;

  // Cancel everything still live at the end of the run. The position is NOT
  // liquidated; the run ends holding it, marked at the last price.
  void finish() noexcept;

  // Mark the portfolio at a price on the engine clock. Called by the run loop
  // once per event, after the strategy has had its chance to react.
  void mark(double price, std::int64_t engine_ts_ns) noexcept {
    portfolio_.mark(price, engine_ts_ns);
  }

  [[nodiscard]] const Portfolio& portfolio() const noexcept { return portfolio_; }
  [[nodiscard]] const L1Book& book() const noexcept { return book_; }
  [[nodiscard]] std::span<const std::uint64_t> latency_samples() const noexcept {
    return latency_.first(latency_count_);
  }
  [[nodiscard]] std::uint64_t latency_overflow() const noexcept { return latency_overflow_; }
  [[nodiscard]] std::uint64_t invariant_violations() const noexcept { return violations_; }

  [[nodiscard]] std::uint64_t orders_submitted() const noexcept { return submitted_; }
  [[nodiscard]] std::uint64_t orders_filled() const noexcept { return filled_orders_; }
  [[nodiscard]] std::uint64_t orders_rejected() const noexcept { return rejected_; }
  [[nodiscard]] std::uint64_t orders_cancelled() const noexcept { return cancelled_; }
  [[nodiscard]] std::uint64_t fills() const noexcept { return fills_; }
  [[nodiscard]] std::uint64_t partial_fills() const noexcept { return partial_; }
  [[nodiscard]] std::size_t resting_orders() const noexcept { return resting_count_; }
  [[nodiscard]] double last_price() const noexcept { return last_price_; }
  [[nodiscard]] const OrderState* order(std::uint64_t order_id) const noexcept;

 private:
  struct PendingOrder {
    std::uint64_t order_id = 0;
    std::int64_t arrival_ts_ns = 0;
  };

  // One execution path shared by every order type.
  void execute(OrderState& order, double price, double quantity, bool maker,
               std::int64_t ts_ns, std::uint64_t event_index) noexcept;

  void reject(OrderState& order, std::uint32_t reason) noexcept;
  void cancel_remainder(OrderState& order) noexcept;

  void drain_arrivals(const MarketEvent& event, std::int64_t now_ns) noexcept;
  void activate(OrderState& order, const MarketEvent& event,
                std::int64_t now_ns) noexcept;
  void execute_taker(OrderState& order, const MarketEvent& event,
                     std::int64_t now_ns, double limit_price,
                     bool enforce_limit) noexcept;
  void sweep_resting(const MarketEvent& event, std::int64_t now_ns) noexcept;
  void rest(OrderState& order) noexcept;
  void unlink_resting(std::size_t index) noexcept;

  [[nodiscard]] bool executable_price(Side taker, double& price,
                                      double& size) const noexcept;
  [[nodiscard]] double apply_slippage(Side taker, double price, double limit,
                                      bool enforce_limit) const noexcept;
  [[nodiscard]] bool limit_crosses(Side side, double limit,
                                   const MarketEvent& event) const noexcept;

  ExecutionConfig config_{};
  RunMode mode_ = RunMode::bars;
  Portfolio portfolio_{};
  L1Book book_{};
  SPSCRingBuffer<PendingOrder, kPendingCapacity> pending_{};

  std::span<OrderState> orders_{};
  std::span<std::uint64_t> latency_{};
  std::size_t latency_count_ = 0;
  std::uint64_t latency_overflow_ = 0;

  // Resting orders as ids into orders_, scanned in insertion order. Linear
  // because the cap is small (256 by default) and zero-allocation matters more
  // than asymptotics at this depth; a strategy that rests thousands of orders
  // at once is the case to revisit.
  std::uint64_t resting_[kMaxRestingOrders]{};
  std::size_t resting_count_ = 0;

  std::uint64_t next_order_id_ = 1;
  std::uint64_t submitted_ = 0;
  std::uint64_t filled_orders_ = 0;
  std::uint64_t rejected_ = 0;
  std::uint64_t cancelled_ = 0;
  std::uint64_t fills_ = 0;
  std::uint64_t partial_ = 0;
  std::uint64_t violations_ = 0;
  std::size_t order_mask_ = 0;
  double last_price_ = 0.0;
  bool valid_ = false;
};

// ---------------------------------------------------------- run loops ----
namespace detail {

template <class Strategy>
[[nodiscard]] BacktestResult run(const MappedDataset& dataset, Strategy& strategy,
                                 const ExecutionConfig& config, RunMode mode,
                                 RunRange range = RunRange{},
                                 ArenaAllocator* external_arena = nullptr) {
  static_assert(StrategyConcept<Strategy>,
                "a strategy must provide on_start, on_event and on_finish");

  BacktestResult result;
  result.mode = mode;

  const std::uint64_t rows = dataset.rows();
  if (rows == 0) {
    result.status = RunStatus::empty_dataset;
    return result;
  }
  // A windowed run keeps absolute row indices for the strategy (indicators are
  // computed over the whole dataset once) while its own buffers are sized for
  // the window only.
  const std::uint64_t last = range.resolve(rows);
  const std::uint64_t first = range.begin < last ? range.begin : last;
  const std::size_t count = static_cast<std::size_t>(last - first);
  if (count == 0) {
    result.status = RunStatus::empty_dataset;
    return result;
  }
  result.range_begin = first;
  result.range_end = last;

  // Columns are located by role, not by position: the schema is validated at
  // open time and a bar file is (ts, open, high, low, close, volume) while a
  // tick file is (ts, price, size, side, type, seq).
  std::span<const std::int64_t> ts =
      dataset.column_by_role<std::int64_t>(ColumnRole::timestamp);
  std::span<const double> close;
  std::span<const double> high;
  std::span<const double> low;
  std::span<const double> open;
  std::span<const double> volume =
      dataset.column_by_role<double>(ColumnRole::volume);
  std::span<const double> tick_size;
  std::span<const std::int8_t> tick_side;
  std::span<const std::uint8_t> tick_type;

  if (mode == RunMode::bars) {
    open = dataset.column_by_role<double>(ColumnRole::price, 0);
    high = dataset.column_by_role<double>(ColumnRole::price, 1);
    low = dataset.column_by_role<double>(ColumnRole::price, 2);
    close = dataset.column_by_role<double>(ColumnRole::price, 3);
    if (open.size() != rows || high.size() != rows || low.size() != rows ||
        close.size() != rows || volume.size() != rows) {
      result.status = RunStatus::unknown_schema;
      return result;
    }
  } else {
    close = dataset.column_by_role<double>(ColumnRole::price, 0);
    tick_size = dataset.column_by_role<double>(ColumnRole::volume, 0);
    tick_side = dataset.column_by_role<std::int8_t>(ColumnRole::side, 0);
    tick_type = dataset.column_by_role<std::uint8_t>(ColumnRole::flag, 0);
    if (close.size() != rows || tick_size.size() != rows ||
        tick_side.size() != rows || tick_type.size() != rows) {
      result.status = RunStatus::unknown_schema;
      return result;
    }
  }
  if (ts.size() != rows) {
    result.status = RunStatus::unknown_schema;
    return result;
  }

  // The window is a view, not a copy: every column is sliced to the same rows
  // the loop covers, and the strategy still sees absolute row indices.
  const auto window = [first, count](auto full) {
    return full.subspan(static_cast<std::size_t>(first), count);
  };
  ts = window(ts);
  close = window(close);
  open = window(open);
  high = window(high);
  low = window(low);
  volume = window(volume);
  tick_size = window(tick_size);
  tick_side = window(tick_side);
  tick_type = window(tick_type);

  // Everything the run allocates comes from one block: the equity curve, the
  // timestamps that go with it, the order table, the latency samples and the
  // strategy's indicator columns.
  const std::size_t order_slots = config.order_slots;
  const std::size_t latency_capacity =
      config.latency_sample_capacity < ExecutionEngine::kMaxLatencySamples
          ? config.latency_sample_capacity
          : ExecutionEngine::kMaxLatencySamples;

  // Budget: 64 B per event (equity + stamps + two indicator columns with
  // headroom), the order table, the latency buffer and a 1 MiB margin. A run
  // that needs more sets ExecutionConfig::arena_bytes explicitly.
  // Budget by the *dataset* size, not the window: a strategy computes its
  // indicator columns over every row in on_start, so a 20k-row window of a
  // 200k-row dataset still needs columns for 200k rows. Budgeting by `count`
  // here silently starved the arena and left the strategy with no signals.
  const std::size_t budget_rows = static_cast<std::size_t>(rows);
  const std::size_t derived = budget_rows * 64u +
                              order_slots * sizeof(OrderState) +
                              latency_capacity * sizeof(std::uint64_t) +
                              (std::size_t{1} << 20);
  const std::size_t arena_bytes = config.arena_bytes != 0 ? config.arena_bytes : derived;
  // A sweep hands in a per-worker arena so a thousand runs reuse one block.
  // Everything the run allocates then lives until the caller's next reset();
  // that is what makes the equity curve safe to read after the call.
  std::optional<ArenaAllocator> owned;
  if (external_arena == nullptr) {
    owned.emplace(arena_bytes);
  } else {
    external_arena->reset();
  }
  ArenaAllocator& arena = external_arena != nullptr ? *external_arena : *owned;
  if (!arena.valid() || (external_arena != nullptr && arena.capacity() < arena_bytes)) {
    result.status = RunStatus::out_of_memory;
    return result;
  }

  const std::span<double> equity = arena.allocate_array<double>(count);
  const std::span<std::int64_t> stamps = arena.allocate_array<std::int64_t>(count);
  const std::span<OrderState> order_states = arena.allocate_array<OrderState>(order_slots);
  const std::span<std::uint64_t> latency =
      arena.allocate_array<std::uint64_t>(latency_capacity);

  if (equity.size() != count || stamps.size() != count ||
      (order_slots != 0 && order_states.empty()) ||
      (latency_capacity != 0 && latency.empty())) {
    result.status = RunStatus::out_of_memory;
    return result;
  }

  ExecutionEngine engine(config, mode, equity, stamps, order_states, latency);
  if (!engine.valid()) {
    result.status = RunStatus::invalid_config;
    return result;
  }

  StrategyContext context(dataset, arena, engine, mode);
  strategy.on_start(context);
  // A strategy can decline to start (missing schema, arena exhausted). That is
  // a failed run, not an empty one: report it instead of trading nothing.
  if constexpr (requires { strategy.ready(); }) {
    if (!strategy.ready()) {
      result.status = RunStatus::unknown_schema;
      return result;
    }
  }

  const auto started = std::chrono::steady_clock::now();

  for (std::size_t i = 0; i < count; ++i) {
    MarketEvent event;
    event.ts_ns = ts[i];
    event.index = first + i;

    if (mode == RunMode::bars) {
      event.kind = 0;
      event.open = open[i];
      event.high = high[i];
      event.low = low[i];
      event.price = close[i];
      event.volume = volume[i];
      event.side = 0;
    } else {
      event.price = close[i];
      event.volume = tick_size[i];
      event.side = tick_side[i];
      event.kind = tick_type[i] == 1 ? 2 : 1;
      if (event.kind == 2) {
        event.quote_price = close[i];
        event.quote_size = tick_size[i];
      }
      event.open = event.high = event.low = event.price;
    }

    const std::int64_t now = event.ts_ns + config.feed_latency_ns;
    context.advance_to(now);
    engine.on_event(event, now);
    strategy.on_event(event, context);
    // Mark after the strategy has acted: an order submitted now cannot fill
    // until its latency has elapsed, so the mark reflects the visible market.
    engine.mark(event.price, now);
    ++result.events;
  }

  strategy.on_finish(context);
  engine.finish();

  const auto finished = std::chrono::steady_clock::now();
  const std::chrono::duration<double> elapsed = finished - started;
  result.wall_seconds = elapsed.count();

  result.metrics = engine.portfolio().metrics();
  result.initial_equity = engine.portfolio().initial_cash();
  result.final_equity = engine.portfolio().equity();
  result.fees_paid = engine.portfolio().fees_paid();
  result.final_position = engine.portfolio().position();
  result.final_average_cost = engine.portfolio().average_cost();
  result.last_price = engine.last_price();
  result.orders_submitted = engine.orders_submitted();
  result.orders_filled = engine.orders_filled();
  result.orders_rejected = engine.orders_rejected();
  result.orders_cancelled = engine.orders_cancelled();
  result.fills = engine.fills();
  result.partial_fills = engine.partial_fills();
  result.invariant_violations = engine.invariant_violations();
  result.events_per_second =
      result.wall_seconds > 0.0 ? static_cast<double>(result.events) / result.wall_seconds
                                : 0.0;

  // Publish the curve only when it outlives this call. With a local arena the
  // buffers die at return, and a span into them would be a dangling pointer.
  if (external_arena != nullptr) {
    result.equity_curve = std::span<const double>(equity.data(), count);
    result.equity_timestamps = std::span<const std::int64_t>(stamps.data(), count);
  }

  // Latency percentiles need the samples sorted; sort the writable buffer in
  // place before copying the summary out (it lives in this function's arena).
  const std::span<const std::uint64_t> samples = engine.latency_samples();
  const std::span<std::uint64_t> scratch =
      arena.allocate_array<std::uint64_t>(samples.size());
  std::copy(samples.begin(), samples.end(), scratch.begin());
  std::sort(scratch.begin(), scratch.end());
  result.latency.samples = scratch.size();
  result.latency.overflow = engine.latency_overflow();
  if (!scratch.empty()) {
    double total = 0.0;
    for (std::uint64_t v : scratch) total += static_cast<double>(v);
    result.latency.mean_ns = total / static_cast<double>(scratch.size());
    result.latency.p50_ns = percentile(scratch, 0.50);
    result.latency.p99_ns = percentile(scratch, 0.99);
    result.latency.p999_ns = percentile(scratch, 0.999);
    result.latency.max_ns = static_cast<double>(scratch.back());
  }

  if (result.invariant_violations != 0) result.status = RunStatus::invariants_violated;
  return result;
}

}  // namespace detail

template <class Strategy>
[[nodiscard]] BacktestResult run_bars(const MappedDataset& dataset,
                                      Strategy& strategy,
                                      const ExecutionConfig& config = {}) {
  return detail::run(dataset, strategy, config, RunMode::bars);
}

template <class Strategy>
[[nodiscard]] BacktestResult run_ticks(const MappedDataset& dataset,
                                       Strategy& strategy,
                                       const ExecutionConfig& config = {}) {
  return detail::run(dataset, strategy, config, RunMode::ticks);
}

// Windowed runs, used by walk-forward. Row indices seen by the strategy stay
// absolute, so its indicator columns (computed once over the whole dataset)
// line up with the window.
template <class Strategy>
[[nodiscard]] BacktestResult run_bars(const MappedDataset& dataset,
                                       Strategy& strategy,
                                       const ExecutionConfig& config,
                                       RunRange range) {
  return detail::run(dataset, strategy, config, RunMode::bars, range, nullptr);
}

template <class Strategy>
[[nodiscard]] BacktestResult run_ticks(const MappedDataset& dataset,
                                       Strategy& strategy,
                                       const ExecutionConfig& config,
                                       RunRange range) {
  return detail::run(dataset, strategy, config, RunMode::ticks, range, nullptr);
}

// Runs that reuse a caller-owned arena. The arena is reset first; it must be at
// least `execution_arena_bytes(rows, config)` for the window. In exchange,
// BacktestResult::equity_curve and ::equity_timestamps stay valid until the
// arena is reset again, which is what a sweep and the validation layer use
// instead of copying the curve out of every run.
[[nodiscard]] inline std::size_t execution_arena_bytes(std::uint64_t rows,
                                                        const ExecutionConfig& config) {
  const std::size_t order_slots = config.order_slots;
  const std::size_t latency_capacity =
      config.latency_sample_capacity < ExecutionEngine::kMaxLatencySamples
          ? config.latency_sample_capacity
          : ExecutionEngine::kMaxLatencySamples;
  return rows * 64u + order_slots * sizeof(OrderState) +
         latency_capacity * sizeof(std::uint64_t) + (std::size_t{1} << 20);
}

template <class Strategy>
[[nodiscard]] BacktestResult run_bars_in_arena(const MappedDataset& dataset,
                                                Strategy& strategy,
                                                const ExecutionConfig& config,
                                                ArenaAllocator& arena,
                                                RunRange range = RunRange{}) {
  return detail::run(dataset, strategy, config, RunMode::bars, range, &arena);
}

template <class Strategy>
[[nodiscard]] BacktestResult run_ticks_in_arena(const MappedDataset& dataset,
                                                 Strategy& strategy,
                                                 const ExecutionConfig& config,
                                                 ArenaAllocator& arena,
                                                 RunRange range = RunRange{}) {
  return detail::run(dataset, strategy, config, RunMode::ticks, range, &arena);
}

}  // namespace xylovane
