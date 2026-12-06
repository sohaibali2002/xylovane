// Flat, allocation-free strategy expression tree.
//
// Why an AST at all: a grid sweep needs thousands of strategies that differ
// only in a couple of numbers (a fast EMA period, an RSI threshold). Writing
// one class per family and re-instantiating it per combination works, but then
// every family is a new compile unit and the sweep has to know each one. This
// file gives one small program format and one interpreter:
//
//   * `AstProgram` is a fixed-capacity array of nodes (64) plus four rule
//     slots (long entry / long exit / short entry / short exit). No pointers,
//     no heap, trivially copyable - a per-combination strategy is a memcpy.
//   * Nodes are stored in evaluation order: a node may only reference earlier
//     indices, so one forward pass per event evaluates everything, and there is
//     no recursion, no stack and no branch on node count in the hot path.
//   * Indicator nodes own one precomputed column each, claimed from the run
//     arena at on_start. Per-event work is array reads plus a handful of
//     comparisons.
//   * Crossing (`cross_above`, `cross_below`) compares this event's operands
//     against the previous event's, keeping a copy of the value vector. That
//     costs one 512-byte copy per event for a full program - measurable but
//     honest, and the alternative (a special-cased pair type per indicator)
//     would push the complexity into every strategy instead.
//
// Semantics that matter for reading results:
//   * A comparison with a NaN (an indicator still in warm-up) is false. A rule
//     therefore never fires before its inputs are defined.
//   * Rules are conditions, not orders: a true entry rule means "hold the
//     configured fraction long/short", a true exit means "be flat". The
//     strategy trades the difference between that target and the current
//     position, so a condition that stays true does not spam orders.
//   * `allocation` is a fraction of current equity and the position is always
//     re-derived from it, exactly like the hand-written demo strategies.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

#include "xylovane/engine.hpp"
#include "xylovane/indicators.hpp"

namespace xylovane {

enum class AstOp : std::uint8_t {
  // Leaves.
  constant = 0,
  price_open,
  price_high,
  price_low,
  price_close,   // the trade price on ticks, the close on bars
  price_volume,  // bars: bar volume; ticks: the size of the print

  // Indicator series (own column, computed once in on_start).
  ema,
  sma,
  stddev,
  rsi,
  atr,
  boll_mid,    // sma(period)
  boll_upper,  // sma(period) + 2 * stddev(period)
  boll_lower,  // sma(period) - 2 * stddev(period)

  // Arithmetic.
  add,
  sub,
  mul,
  div,

  // Comparisons (yield 1.0 or 0.0).
  gt,
  lt,
  ge,
  le,
  eq,

  // Edge-triggered comparisons.
  cross_above,
  cross_below,

  // Logic (operands are conditions; any value > 0 counts as true).
  logic_and,
  logic_or,
  logic_not,
};

inline constexpr std::uint8_t kAstInvalid = 0xFF;
inline constexpr std::size_t kMaxAstNodes = 64;
inline constexpr std::size_t kMaxAstSeries = 12;
inline constexpr std::size_t kAstRuleCount = 4;

enum class AstRule : std::uint8_t {
  long_entry = 0,
  long_exit = 1,
  short_entry = 2,
  short_exit = 3,
};

[[nodiscard]] constexpr bool is_indicator(AstOp op) noexcept {
  return op >= AstOp::ema && op <= AstOp::boll_lower;
}

[[nodiscard]] constexpr bool is_binary(AstOp op) noexcept {
  return op >= AstOp::add && op <= AstOp::logic_or;
}

struct AstNode {
  AstOp op = AstOp::constant;
  std::uint8_t lhs = kAstInvalid;
  std::uint8_t rhs = kAstInvalid;
  std::uint16_t period = 0;
  double constant = 0.0;
};

// A strategy as data. Small enough to copy per sweep combination; check
// valid() once after building, never in the event loop.
class AstProgram {
 public:
  std::uint8_t count = 0;
  std::array<AstNode, kMaxAstNodes> nodes{};
  std::array<std::uint8_t, kAstRuleCount> rules{
      kAstInvalid, kAstInvalid, kAstInvalid, kAstInvalid};

  [[nodiscard]] bool valid() const noexcept;

  // Builders. Each returns the node index, or kAstInvalid when the program is
  // full or an operand is out of range.
  std::uint8_t number(double value) noexcept;
  std::uint8_t price(AstOp op) noexcept;
  std::uint8_t indicator(AstOp op, std::uint16_t period) noexcept;
  std::uint8_t unary(AstOp op, std::uint8_t operand) noexcept;
  std::uint8_t binary(AstOp op, std::uint8_t lhs, std::uint8_t rhs) noexcept;
  void rule(AstRule slot, std::uint8_t node) noexcept;

 private:
  std::uint8_t clear_count() noexcept;
  [[nodiscard]] bool usable(std::uint8_t index) const noexcept {
    return index != kAstInvalid && index < count;
  }
};

struct AstStrategyConfig {
  double allocation = 0.95;           // fraction of equity deployed
  double min_trade_notional = 100.0;  // ignore rebalances smaller than this
  bool allow_short = true;            // false clamps short entries to flat
};

// A read-only supplier of indicator columns that were computed somewhere else.
// A grid sweep shares one cache of EMA columns across every combination instead
// of recomputing them per run, and a strategy that is handed this source binds
// the cached columns in on_start rather than allocating and computing its own.
//
// A function pointer rather than a virtual base: the call happens once per
// indicator node at start-up, never in the event loop, and this keeps the
// strategy a plain value type with no vtable.
struct AstSeriesSource {
  const void* context = nullptr;
  std::span<const double> (*lookup)(const void* context, AstOp op,
                                    std::uint16_t period) noexcept = nullptr;

  [[nodiscard]] std::span<const double> find(AstOp op,
                                             std::uint16_t period) const noexcept {
    return lookup == nullptr ? std::span<const double>{}
                             : lookup(context, op, period);
  }
};

// Compute one indicator column of `out.size()` values over the whole dataset.
//
// This is the single implementation used by AstStrategy::on_start and by the
// sweep's IndicatorCache, so a cached column and an uncached one cannot drift
// apart: same code, same input, same bytes out.
//
// `scratch` supplies temporary columns (a Bollinger band needs one); ATR needs
// bar high/low and fails on a tick dataset, which has no such columns.
[[nodiscard]] bool compute_indicator_column(AstOp op, std::size_t period,
                                            std::span<const double> close,
                                            std::span<const double> high,
                                            std::span<const double> low,
                                            std::span<double> out,
                                            ArenaAllocator& scratch);

// The interpreter. Implements the CRTP strategy interface used by run_bars and
// run_ticks; nothing here is virtual.
class AstStrategy {
 public:
  AstStrategy() = default;
  explicit AstStrategy(AstProgram program,
                       AstStrategyConfig config = AstStrategyConfig{})
      : program_(program), config_(config) {}

  // Bind a cache of precomputed indicator columns. Call before on_start (the
  // engine calls on_start itself, so set this on the strategy object first);
  // nodes whose (op, period) the cache knows bind its buffer instead of
  // allocating and computing one, and everything else falls back to computing.
  void bind_series(AstSeriesSource source) noexcept { series_source_ = source; }

  void on_start(StrategyContext& context);
  void on_event(const MarketEvent& event, StrategyContext& context);
  void on_finish(StrategyContext&) noexcept {}

  [[nodiscard]] bool ready() const noexcept { return ready_; }
  // Number of indicator columns the last on_start bound, whether computed into
  // the arena or taken from a bound cache. Exposed for cache tests.
  [[nodiscard]] std::size_t series_count() const noexcept { return series_count_; }
  [[nodiscard]] const AstProgram& program() const noexcept { return program_; }
  [[nodiscard]] const AstStrategyConfig& config() const noexcept { return config_; }

  // Exposed for tests: evaluate every node for one event and return the value
  // of `node`. Does not submit orders and does not touch the position.
  [[nodiscard]] double value_for_test(const MarketEvent& event,
                                      std::uint8_t node) noexcept;

 private:
  // Fill values_ for this event. One forward pass, no recursion.
  void evaluate(const MarketEvent& event) noexcept;
  [[nodiscard]] bool rule_true(AstRule slot) const noexcept;
  void trade_to(double target, const MarketEvent& event,
                StrategyContext& context) noexcept;
  [[nodiscard]] double target_units(const MarketEvent& event,
                                    StrategyContext& context) const noexcept;

  AstProgram program_{};
  AstStrategyConfig config_{};

  std::span<const double> open_{};
  std::span<const double> high_{};
  std::span<const double> low_{};
  std::span<const double> close_{};
  std::span<const double> volume_{};

  // One column per indicator node (in node order) and the mapping node -> slot.
  // Columns are read-only: they are either claimed from the run arena or bound
  // from a shared IndicatorCache, and the interpreter only ever reads them.
  std::array<const double*, kMaxAstSeries> series_{};
  std::array<std::uint8_t, kMaxAstNodes> series_for_node_{};
  AstSeriesSource series_source_{};
  // (only indicator nodes get a slot)
  std::size_t series_count_ = 0;
  std::size_t rows_ = 0;

  std::array<double, kMaxAstNodes> values_{};
  std::array<double, kMaxAstNodes> previous_{};
  bool have_previous_ = false;
  bool ready_ = false;
};

// ---------------------------------------------------------- builders ------

// EMA crossing: long while the fast EMA is above the slow one, short while it
// is below. This is the AST form of the hand-written EmaCrossStrategy, with the
// same edge-triggered behaviour (cross rules, not level rules).
[[nodiscard]] AstProgram make_ema_cross_program(std::uint16_t fast_period,
                                                std::uint16_t slow_period);

// RSI mean reversion: enter long below `oversold`, leave above `exit_level`.
// Long only by default; no short leg, because a symmetric RSI short is a
// different claim about the data and this repository does not make it.
[[nodiscard]] AstProgram make_rsi_program(std::uint16_t period,
                                          double oversold, double exit_level);

}  // namespace xylovane
