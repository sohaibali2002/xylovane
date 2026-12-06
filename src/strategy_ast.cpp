// Flat strategy AST: builder, interpreter and the two standard programs.
#include "xylovane/strategy_ast.hpp"

#include <algorithm>

namespace xylovane {
namespace {

// Bollinger band width in standard deviations. Fixed at the conventional 2.0;
// a per-node k would be another number to sweep, and the sweep already covers
// the period.
constexpr double kBollingerK = 2.0;

}  // namespace

// ---------------------------------------------------------- program --------
bool AstProgram::valid() const noexcept {
  if (count == 0) return false;
  const bool any_rule = rules[0] != kAstInvalid || rules[1] != kAstInvalid ||
                        rules[2] != kAstInvalid || rules[3] != kAstInvalid;
  if (!any_rule) return false;
  for (std::uint8_t i = 0; i < count; ++i) {
    const AstNode& node = nodes[i];
    switch (node.op) {
      case AstOp::constant:
        break;
      case AstOp::price_open:
      case AstOp::price_high:
      case AstOp::price_low:
      case AstOp::price_close:
      case AstOp::price_volume:
        break;
      case AstOp::ema:
      case AstOp::sma:
      case AstOp::stddev:
      case AstOp::rsi:
      case AstOp::atr:
      case AstOp::boll_mid:
      case AstOp::boll_upper:
      case AstOp::boll_lower:
        if (node.period == 0) return false;
        break;
      case AstOp::logic_not:
        if (!usable(node.lhs)) return false;
        break;
      case AstOp::add:
      case AstOp::sub:
      case AstOp::mul:
      case AstOp::div:
      case AstOp::gt:
      case AstOp::lt:
      case AstOp::ge:
      case AstOp::le:
      case AstOp::eq:
      case AstOp::cross_above:
      case AstOp::cross_below:
      case AstOp::logic_and:
      case AstOp::logic_or:
        if (!usable(node.lhs) || !usable(node.rhs)) return false;
        break;
    }
    // Operands must precede the node, or the single forward pass is wrong.
    if (node.lhs != kAstInvalid && node.lhs >= i) return false;
    if (node.rhs != kAstInvalid && node.rhs >= i) return false;
  }
  for (std::uint8_t r = 0; r < kAstRuleCount; ++r) {
    if (rules[r] != kAstInvalid && rules[r] >= count) return false;
  }
  return true;
}

std::uint8_t AstProgram::clear_count() noexcept {
  if (count >= kMaxAstNodes) return kAstInvalid;
  nodes[count] = AstNode{};
  return count;
}

std::uint8_t AstProgram::number(double value) noexcept {
  const std::uint8_t index = clear_count();
  if (index == kAstInvalid) return kAstInvalid;
  nodes[index].op = AstOp::constant;
  nodes[index].constant = value;
  count = static_cast<std::uint8_t>(index + 1);
  return index;
}

std::uint8_t AstProgram::price(AstOp op) noexcept {
  if (op < AstOp::price_open || op > AstOp::price_volume) return kAstInvalid;
  const std::uint8_t index = clear_count();
  if (index == kAstInvalid) return kAstInvalid;
  nodes[index].op = op;
  count = static_cast<std::uint8_t>(index + 1);
  return index;
}

std::uint8_t AstProgram::indicator(AstOp op, std::uint16_t period) noexcept {
  if (!is_indicator(op) || period == 0) return kAstInvalid;
  const std::uint8_t index = clear_count();
  if (index == kAstInvalid) return kAstInvalid;
  nodes[index].op = op;
  nodes[index].period = period;
  count = static_cast<std::uint8_t>(index + 1);
  return index;
}

std::uint8_t AstProgram::unary(AstOp op, std::uint8_t operand) noexcept {
  if (op != AstOp::logic_not || !usable(operand)) return kAstInvalid;
  const std::uint8_t index = clear_count();
  if (index == kAstInvalid) return kAstInvalid;
  nodes[index].op = op;
  nodes[index].lhs = operand;
  count = static_cast<std::uint8_t>(index + 1);
  return index;
}

std::uint8_t AstProgram::binary(AstOp op, std::uint8_t lhs,
                                std::uint8_t rhs) noexcept {
  if (!is_binary(op) || !usable(lhs) || !usable(rhs)) return kAstInvalid;
  const std::uint8_t index = clear_count();
  if (index == kAstInvalid) return kAstInvalid;
  nodes[index].op = op;
  nodes[index].lhs = lhs;
  nodes[index].rhs = rhs;
  count = static_cast<std::uint8_t>(index + 1);
  return index;
}

void AstProgram::rule(AstRule slot, std::uint8_t node) noexcept {
  const auto index = static_cast<std::size_t>(slot);
  if (index < kAstRuleCount) rules[index] = node;
}

// ---------------------------------------------------------- strategy ------
void AstStrategy::on_start(StrategyContext& context) {
  ready_ = false;
  series_count_ = 0;
  have_previous_ = false;
  if (!program_.valid()) return;

  const MappedDataset& dataset = context.dataset();
  rows_ = static_cast<std::size_t>(dataset.rows());
  if (rows_ == 0) return;

  // Columns by role, never by position: the same strategy runs on bars and on
  // ticks, and a file whose schema does not fit is refused rather than read
  // with the wrong stride.
  if (context.mode() == RunMode::bars) {
    open_ = dataset.column_by_role<double>(ColumnRole::price, 0);
    high_ = dataset.column_by_role<double>(ColumnRole::price, 1);
    low_ = dataset.column_by_role<double>(ColumnRole::price, 2);
    close_ = dataset.column_by_role<double>(ColumnRole::price, 3);
  } else {
    close_ = dataset.column_by_role<double>(ColumnRole::price, 0);
  }
  volume_ = dataset.column_by_role<double>(ColumnRole::volume, 0);
  if (close_.size() != rows_) return;

  ArenaAllocator& arena = context.scratch();
  for (std::uint8_t i = 0; i < program_.count; ++i) {
    const AstNode& node = program_.nodes[i];
    if (!is_indicator(node.op)) continue;
    if (series_count_ >= kMaxAstSeries) return;

    std::span<double> out = arena.allocate_array<double>(rows_);
    if (out.empty()) return;  // arena exhausted: the run will fail loudly
    const std::size_t period = node.period;
    bool ok = true;

    switch (node.op) {
      case AstOp::ema:
        ok = ema(close_, period, out);
        break;
      case AstOp::sma:
      case AstOp::boll_mid:
        ok = sma(close_, period, out);
        break;
      case AstOp::stddev:
        ok = rolling_stddev(close_, period, out);
        break;
      case AstOp::rsi:
        ok = rsi(close_, period, out);
        break;
      case AstOp::atr:
        // ATR needs bar high/low; on a tick dataset those columns do not
        // exist and the strategy refuses to start rather than inventing them.
        ok = !high_.empty() && atr(high_, low_, close_, period, out);
        break;
      case AstOp::boll_upper:
      case AstOp::boll_lower: {
        std::span<double> middle = arena.allocate_array<double>(rows_);
        std::span<double> spread = arena.allocate_array<double>(rows_);
        if (middle.empty() || spread.empty()) return;
        const bool bands = sma(close_, period, middle) &&
                           rolling_stddev(close_, period, spread);
        if (bands) {
          const double sign = node.op == AstOp::boll_upper ? 1.0 : -1.0;
          for (std::size_t r = 0; r < rows_; ++r) {
            out[r] = middle[r] + sign * kBollingerK * spread[r];
          }
        }
        ok = bands;
        break;
      }
      default:
        ok = false;  // not an indicator op
        break;
    }
    if (!ok) return;

    series_for_node_[i] = static_cast<std::uint8_t>(series_count_);
    series_[series_count_] = out.data();
    ++series_count_;
  }

  ready_ = true;
}

void AstStrategy::evaluate(const MarketEvent& event) noexcept {
  const std::size_t row = static_cast<std::size_t>(event.index);
  for (std::uint8_t i = 0; i < program_.count; ++i) {
    const AstNode& node = program_.nodes[i];
    double value = 0.0;
    switch (node.op) {
      case AstOp::constant:
        value = node.constant;
        break;
      case AstOp::price_open:
        value = event.open;
        break;
      case AstOp::price_high:
        value = event.high;
        break;
      case AstOp::price_low:
        value = event.low;
        break;
      case AstOp::price_close:
        value = event.price;
        break;
      case AstOp::price_volume:
        value = event.volume;
        break;
      case AstOp::ema:
      case AstOp::sma:
      case AstOp::stddev:
      case AstOp::rsi:
      case AstOp::atr:
      case AstOp::boll_mid:
      case AstOp::boll_upper:
      case AstOp::boll_lower:
        value = series_[series_for_node_[i]][row];
        break;
      case AstOp::add:
        value = values_[node.lhs] + values_[node.rhs];
        break;
      case AstOp::sub:
        value = values_[node.lhs] - values_[node.rhs];
        break;
      case AstOp::mul:
        value = values_[node.lhs] * values_[node.rhs];
        break;
      case AstOp::div:
        // Division by zero yields +/-inf or NaN, and every comparison against
        // those is false - a rule simply does not fire. No branch needed.
        value = values_[node.lhs] / values_[node.rhs];
        break;
      case AstOp::gt:
        value = values_[node.lhs] > values_[node.rhs] ? 1.0 : 0.0;
        break;
      case AstOp::lt:
        value = values_[node.lhs] < values_[node.rhs] ? 1.0 : 0.0;
        break;
      case AstOp::ge:
        value = values_[node.lhs] >= values_[node.rhs] ? 1.0 : 0.0;
        break;
      case AstOp::le:
        value = values_[node.lhs] <= values_[node.rhs] ? 1.0 : 0.0;
        break;
      case AstOp::eq:
        value = values_[node.lhs] == values_[node.rhs] ? 1.0 : 0.0;
        break;
      case AstOp::cross_above:
        value = (values_[node.lhs] > values_[node.rhs]) &&
                        have_previous_ &&
                        (previous_[node.lhs] <= previous_[node.rhs])
                    ? 1.0
                    : 0.0;
        break;
      case AstOp::cross_below:
        value = (values_[node.lhs] < values_[node.rhs]) &&
                        have_previous_ &&
                        (previous_[node.lhs] >= previous_[node.rhs])
                    ? 1.0
                    : 0.0;
        break;
      case AstOp::logic_and:
        value = (values_[node.lhs] > 0.0) && (values_[node.rhs] > 0.0) ? 1.0 : 0.0;
        break;
      case AstOp::logic_or:
        value = (values_[node.lhs] > 0.0) || (values_[node.rhs] > 0.0) ? 1.0 : 0.0;
        break;
      case AstOp::logic_not:
        value = values_[node.lhs] > 0.0 ? 0.0 : 1.0;
        break;
    }
    // The previous-value slot is refreshed at the end of the pass, so a cross
    // compares this event against the immediately preceding one.
    values_[i] = value;
  }
}

double AstStrategy::value_for_test(const MarketEvent& event,
                                   std::uint8_t node) noexcept {
  evaluate(event);
  previous_ = values_;
  have_previous_ = true;
  return node < program_.count ? values_[node] : 0.0;
}

bool AstStrategy::rule_true(AstRule slot) const noexcept {
  const std::uint8_t node = program_.rules[static_cast<std::size_t>(slot)];
  return node != kAstInvalid && values_[node] > 0.0;
}

double AstStrategy::target_units(const MarketEvent& event,
                                 StrategyContext& context) const noexcept {
  const double price = event.price;
  if (!(price > 0.0)) return 0.0;
  const double units = std::floor(context.equity() * config_.allocation / price);
  return units > 0.0 ? units : 0.0;
}

void AstStrategy::trade_to(double target, const MarketEvent& event,
                           StrategyContext& context) noexcept {
  const double price = event.price;
  const double position = context.position();
  const double delta = target - position;
  if (std::fabs(delta) * price < config_.min_trade_notional) return;

  OrderRequest request;
  request.side = delta > 0.0 ? Side::buy : Side::sell;
  request.type = OrderType::market;
  request.quantity = std::fabs(delta);
  request.client_id = event.index;
  context.submit(request);
}

void AstStrategy::on_event(const MarketEvent& event, StrategyContext& context) {
  if (!ready_ || event.index >= rows_) return;
  if (!(event.price > 0.0)) return;

  evaluate(event);
  previous_ = values_;
  have_previous_ = true;

  const double position = context.position();
  // Exits before entries: a bar that closes a long and opens a short happens
  // in two engine steps on the next event, which keeps every fill explainable
  // from a single rule.
  if (rule_true(AstRule::long_exit) && position > 0.0) {
    trade_to(0.0, event, context);
    return;
  }
  if (rule_true(AstRule::short_exit) && position < 0.0) {
    trade_to(0.0, event, context);
    return;
  }
  const double units = target_units(event, context);
  if (units <= 0.0) return;
  if (rule_true(AstRule::long_entry) && position <= 0.0) {
    trade_to(units, event, context);
  } else if (config_.allow_short && rule_true(AstRule::short_entry) &&
             position >= 0.0) {
    trade_to(-units, event, context);
  }
}

// ---------------------------------------------------------- builders ------
AstProgram make_ema_cross_program(std::uint16_t fast_period,
                                  std::uint16_t slow_period) {
  AstProgram program;
  if (fast_period == 0 || slow_period <= fast_period) return program;
  const std::uint8_t fast = program.indicator(AstOp::ema, fast_period);
  const std::uint8_t slow = program.indicator(AstOp::ema, slow_period);
  const std::uint8_t up = program.binary(AstOp::cross_above, fast, slow);
  const std::uint8_t down = program.binary(AstOp::cross_below, fast, slow);
  // A null rule (kAstInvalid) is legal: the short legs are simply disabled
  // when the caller wants a long-only sweep.
  program.rule(AstRule::long_entry, up);
  program.rule(AstRule::long_exit, down);
  program.rule(AstRule::short_entry, down);
  program.rule(AstRule::short_exit, up);
  return program;
}

AstProgram make_rsi_program(std::uint16_t period, double oversold,
                            double exit_level) {
  AstProgram program;
  if (period == 0 || !(exit_level > oversold)) return program;
  const std::uint8_t r = program.indicator(AstOp::rsi, period);
  const std::uint8_t oversold_node = program.number(oversold);
  const std::uint8_t exit_node = program.number(exit_level);
  const std::uint8_t buy = program.binary(AstOp::lt, r, oversold_node);
  const std::uint8_t sell = program.binary(AstOp::gt, r, exit_node);
  program.rule(AstRule::long_entry, buy);
  program.rule(AstRule::long_exit, sell);
  return program;
}

}  // namespace xylovane
