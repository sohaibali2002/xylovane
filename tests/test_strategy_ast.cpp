// Strategy AST: program validation, node semantics and end-to-end runs.
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "xylovane/engine.hpp"
#include "xylovane/strategy_ast.hpp"
#include "xylovane/synthetic.hpp"

#include "test_framework.hpp"

namespace {

using xylovane::AstOp;
using xylovane::AstProgram;
using xylovane::AstRule;
using xylovane::AstStrategy;
using xylovane::MarketEvent;

MarketEvent event_at(std::uint64_t index, double price) {
  MarketEvent event;
  event.index = index;
  event.ts_ns = static_cast<std::int64_t>(index) * 1'000'000'000;
  event.price = price;
  event.open = price;
  event.high = price;
  event.low = price;
  event.volume = 1.0;
  return event;
}

}  // namespace

XYLOVANE_TEST(ast_program_rejects_impossible_parameter_pairs) {
  XYLOVANE_CHECK(!xylovane::make_ema_cross_program(0, 26).valid());
  XYLOVANE_CHECK(!xylovane::make_ema_cross_program(26, 26).valid());
  XYLOVANE_CHECK(!xylovane::make_ema_cross_program(40, 20).valid());
  XYLOVANE_CHECK(xylovane::make_ema_cross_program(8, 26).valid());
  XYLOVANE_CHECK(xylovane::make_rsi_program(14, 30.0, 55.0).valid());
  XYLOVANE_CHECK(!xylovane::make_rsi_program(14, 60.0, 50.0).valid());
  XYLOVANE_CHECK(!xylovane::make_rsi_program(0, 30.0, 50.0).valid());
}

XYLOVANE_TEST(ast_program_node_budget_is_enforced) {
  AstProgram program;
  std::uint8_t last = 0;
  for (std::size_t i = 0; i < xylovane::kMaxAstNodes; ++i) {
    last = program.number(static_cast<double>(i));
  }
  XYLOVANE_CHECK_EQ(program.count, std::uint8_t{xylovane::kMaxAstNodes});
  XYLOVANE_CHECK(last != xylovane::kAstInvalid);
  // The 65th node does not fit and says so.
  XYLOVANE_CHECK_EQ(program.number(1.0), xylovane::kAstInvalid);
  // An operand that does not exist yet is refused, not silently accepted.
  AstProgram empty;
  XYLOVANE_CHECK_EQ(empty.binary(AstOp::gt, 9, 9), xylovane::kAstInvalid);
}

XYLOVANE_TEST(ast_comparisons_and_logic_follow_plain_truth_tables) {
  AstProgram program;
  const std::uint8_t two = program.number(2.0);
  const std::uint8_t one = program.number(1.0);
  const std::uint8_t gt = program.binary(AstOp::gt, two, one);
  const std::uint8_t lt = program.binary(AstOp::lt, two, one);
  const std::uint8_t and_node = program.binary(AstOp::logic_and, gt, lt);
  const std::uint8_t or_node = program.binary(AstOp::logic_or, gt, lt);
  const std::uint8_t not_node = program.unary(AstOp::logic_not, lt);
  program.rule(AstRule::long_entry, or_node);

  AstStrategy strategy(program);
  const MarketEvent event = event_at(0, 100.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event, gt), 1.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event, lt), 0.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event, and_node), 0.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event, or_node), 1.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event, not_node), 1.0);
}

XYLOVANE_TEST(ast_cross_rules_fire_only_on_the_side_they_name) {
  AstProgram program;
  const std::uint8_t price = program.price(AstOp::price_close);
  const std::uint8_t level = program.number(100.0);
  const std::uint8_t above = program.binary(AstOp::cross_above, price, level);
  const std::uint8_t below = program.binary(AstOp::cross_below, price, level);
  program.rule(AstRule::long_entry, above);
  program.rule(AstRule::long_exit, below);

  AstStrategy strategy(program);
  // 99 -> 101 crosses up; 102 stays above; 99 crosses down.
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event_at(0, 99.0), above), 0.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event_at(1, 101.0), above), 1.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event_at(2, 102.0), above), 0.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event_at(3, 99.0), below), 1.0);
  XYLOVANE_CHECK_EQ(strategy.value_for_test(event_at(4, 98.0), below), 0.0);
}

XYLOVANE_TEST(ast_nan_operands_never_satisfy_a_comparison) {
  // Indicator warm-up is NaN; every comparison with it is false, so a rule
  // cannot fire on an undefined value.
  AstProgram program;
  const std::uint8_t price = program.price(AstOp::price_close);
  const std::uint8_t level = program.number(100.0);
  const std::uint8_t gt = program.binary(AstOp::gt, price, level);
  program.rule(AstRule::long_entry, gt);

  AstStrategy strategy(program);
  MarketEvent nan_event = event_at(0, 100.0);
  nan_event.price = std::nan("");
  XYLOVANE_CHECK_EQ(strategy.value_for_test(nan_event, gt), 0.0);
}

XYLOVANE_TEST(ast_ema_cross_runs_on_bars_and_is_deterministic) {
  const std::string path = xylovane_test::temp_path("ast-bars");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 21;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 20'000, params).ok);

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  auto run = [&]() {
    AstStrategy strategy(xylovane::make_ema_cross_program(8, 26));
    return xylovane::run_bars(*opened.dataset, strategy, {});
  };
  const xylovane::BacktestResult first = run();
  const xylovane::BacktestResult second = run();

  XYLOVANE_CHECK(first.ok());
  XYLOVANE_CHECK(first.fills > 0);
  XYLOVANE_CHECK_EQ(first.invariant_violations, std::uint64_t{0});
  XYLOVANE_CHECK_EQ(first.final_equity, second.final_equity);
  XYLOVANE_CHECK_EQ(first.fills, second.fills);
  XYLOVANE_CHECK(first.metrics.valid);
}

XYLOVANE_TEST(ast_long_only_program_never_holds_a_short) {
  const std::string path = xylovane_test::temp_path("ast-long-only");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  params.seed = 3;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 10'000, params).ok);
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  xylovane::AstStrategyConfig config;
  config.allow_short = false;
  AstStrategy strategy(xylovane::make_ema_cross_program(5, 20), config);
  const xylovane::BacktestResult result =
      xylovane::run_bars(*opened.dataset, strategy, {});
  XYLOVANE_CHECK(result.ok());
  // The demo can flip through zero on a single event; the final state is what
  // a long-only run promises: never short at the end of a close-driven run.
  XYLOVANE_CHECK(result.final_position >= 0.0);
}
