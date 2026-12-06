// The C++ boundary Swift imports: open, generate, run a strategy program,
// sweep with and without the shared indicator cache.
//
// These tests link the shared library and call it through the public header,
// so what is checked here is the surface the app actually sees - including the
// operator numbering mirror - and not a private implementation detail.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>

#include "test_framework.hpp"
#include "xylovane_bridge/XylovaneBridge.h"

namespace {

using xylovane_bridge::AstNodeView;
using xylovane_bridge::AstOperator;
using xylovane_bridge::AstProgramView;
using xylovane_bridge::AstRunConfig;
using xylovane_bridge::BacktestSummary;
using xylovane_bridge::DatasetHandle;
using xylovane_bridge::Status;

std::int32_t op(AstOperator value) { return static_cast<std::int32_t>(value); }

AstNodeView node(AstOperator value, std::int32_t lhs = -1, std::int32_t rhs = -1,
                 std::int32_t period = 0, double constant = 0.0) {
  AstNodeView out{};
  out.op = op(value);
  out.lhs = lhs;
  out.rhs = rhs;
  out.period = period;
  out.constant = constant;
  return out;
}

// EMA(fast) crosses above EMA(slow) -> long, crosses below -> short. The same
// shape make_ema_cross_program builds, expressed the way the app does.
AstProgramView ema_cross_view(std::int32_t fast, std::int32_t slow) {
  AstProgramView view{};
  view.node_count = 4;
  view.nodes[0] = node(AstOperator::ema, -1, -1, fast);
  view.nodes[1] = node(AstOperator::ema, -1, -1, slow);
  view.nodes[2] = node(AstOperator::cross_above, 0, 1);
  view.nodes[3] = node(AstOperator::cross_below, 0, 1);
  // Rule slots are long entry, long exit, short entry, short exit - the same
  // four legs make_ema_cross_program fills.
  view.rules[0] = 2;
  view.rules[1] = 3;
  view.rules[2] = 3;
  view.rules[3] = 2;
  return view;
}

AstRunConfig run_config() {
  AstRunConfig config{};
  config.allocation = 0.95;
  config.initial_cash = 100'000.0;
  config.slippage_bps = 1.0;
  config.taker_fee_bps = 0.5;
  config.maker_fee_bps = 0.2;
  config.allow_short = 1;
  config.latency_feed_ns = 0;
  config.latency_order_ns = 0;
  config.seed = 7;
  return config;
}

struct Fixture {
  std::string path;
  DatasetHandle handle{};
  bool open = false;

  ~Fixture() {
    if (open) xylovane_bridge::close_dataset(&handle);
  }
};

// Generates a small bars file through the bridge and opens it.
bool make_fixture(Fixture& fixture, std::int64_t rows) {
  fixture.path = xylovane_test::temp_path("bridge");
  const xylovane_bridge::BarGenParams params =
      xylovane_bridge::default_bar_gen_params();
  if (xylovane_bridge::generate_bars(fixture.path.c_str(), rows, &params) !=
      Status::ok) {
    return false;
  }
  if (xylovane_bridge::open_dataset(fixture.path.c_str(), &fixture.handle) !=
      Status::ok) {
    return false;
  }
  fixture.open = true;
  return true;
}

}  // namespace

XYLOVANE_TEST(bridge_reports_its_version_and_opens_a_dataset) {
  Fixture fixture;
  XYLOVANE_REQUIRE(make_fixture(fixture, 5'000));
  XYLOVANE_CHECK(std::strstr(xylovane_bridge::bridge_version(), "xylovane-bridge"));
  XYLOVANE_CHECK(xylovane_bridge::dataset_is_open(&fixture.handle));
  XYLOVANE_CHECK_EQ(xylovane_bridge::dataset_row_count(&fixture.handle),
                    std::int64_t{5'000});
  // The close column is reachable by role, which is what a run reads.
  const auto close = xylovane_bridge::dataset_column_by_role(
      &fixture.handle, xylovane_bridge::ColumnRole::price, 3);
  XYLOVANE_CHECK(close.data != nullptr);
  XYLOVANE_CHECK_EQ(close.count, std::int64_t{5'000});
}

XYLOVANE_TEST(bridge_ast_run_matches_the_engine_ema_cross) {
  Fixture fixture;
  XYLOVANE_REQUIRE(make_fixture(fixture, 14'000));

  const AstRunConfig config = run_config();
  BacktestSummary via_ast{};
  XYLOVANE_REQUIRE(xylovane_bridge::ast_run(&fixture.handle, &config,
                                            nullptr, &via_ast) ==
                   Status::invalid_argument);
  XYLOVANE_CHECK(std::strlen(xylovane_bridge::last_error_message()) > 0);

  AstProgramView view = ema_cross_view(8, 30);
  XYLOVANE_CHECK(xylovane_bridge::ast_program_valid(&view));
  XYLOVANE_REQUIRE(xylovane_bridge::ast_run(&fixture.handle, &config, &view,
                                            &via_ast) == Status::ok);
  XYLOVANE_CHECK_EQ(via_ast.status, std::int32_t{0});
  XYLOVANE_CHECK(via_ast.fills > 0);
  XYLOVANE_CHECK(std::isfinite(via_ast.final_equity));

  // The same grid the CLI runs: an EMA-cross backtest must agree with the
  // program the app builds, bit for bit.
  xylovane_bridge::BacktestConfig ema{};
  ema.fast_period = 8;
  ema.slow_period = 30;
  ema.allocation = config.allocation;
  ema.initial_cash = config.initial_cash;
  ema.slippage_bps = config.slippage_bps;
  ema.taker_fee_bps = config.taker_fee_bps;
  ema.maker_fee_bps = config.maker_fee_bps;
  ema.allow_short = config.allow_short;
  ema.latency_feed_ns = config.latency_feed_ns;
  ema.latency_order_ns = config.latency_order_ns;
  ema.seed = config.seed;
  BacktestSummary via_ema{};
  XYLOVANE_REQUIRE(xylovane_bridge::backtest_run(&fixture.handle, &ema,
                                                 &via_ema) == Status::ok);
  XYLOVANE_CHECK_EQ(via_ast.fills, via_ema.fills);
  XYLOVANE_CHECK_EQ(via_ast.final_equity, via_ema.final_equity);

  std::int64_t curve_count = 0;
  const double* curve = xylovane_bridge::backtest_equity_curve(&curve_count);
  XYLOVANE_CHECK(curve != nullptr);
  XYLOVANE_CHECK(curve_count > 0);
  // Validating the program the user just built works on the same curve.
  xylovane_bridge::ValidationSummary validation{};
  XYLOVANE_REQUIRE(xylovane_bridge::backtest_validate(64, 0, 1, &validation) ==
                   Status::ok);
  XYLOVANE_CHECK(validation.valid == 1);
}

XYLOVANE_TEST(bridge_ast_run_refuses_a_forward_reference) {
  Fixture fixture;
  XYLOVANE_REQUIRE(make_fixture(fixture, 3'000));
  AstProgramView view = ema_cross_view(5, 20);
  // Node 0 now points at node 2, which is evaluated later: a cycle.
  view.nodes[0].lhs = 2;
  XYLOVANE_CHECK(!xylovane_bridge::ast_program_valid(&view));
  const AstRunConfig config = run_config();
  BacktestSummary summary{};
  XYLOVANE_CHECK(xylovane_bridge::ast_run(&fixture.handle, &config, &view,
                                          &summary) ==
                 Status::invalid_argument);
}

XYLOVANE_TEST(bridge_operator_arity_matches_the_engine) {
  using xylovane_bridge::AstOperator;
  for (std::int32_t value = static_cast<std::int32_t>(AstOperator::constant);
       value <= static_cast<std::int32_t>(AstOperator::logic_not); ++value) {
    const std::int32_t arity = xylovane_bridge::ast_operator_arity(value);
    XYLOVANE_CHECK(arity == 0 || arity == 1 || arity == 2);
  }
  XYLOVANE_CHECK_EQ(xylovane_bridge::ast_operator_arity(op(AstOperator::ema)), 0);
  XYLOVANE_CHECK_EQ(xylovane_bridge::ast_operator_arity(op(AstOperator::logic_not)), 1);
  XYLOVANE_CHECK_EQ(xylovane_bridge::ast_operator_arity(op(AstOperator::cross_above)), 2);
  XYLOVANE_CHECK_EQ(xylovane_bridge::ast_series_limit(), std::int32_t{12});
}

XYLOVANE_TEST(bridge_sweep_runs_and_reports_its_cache_state) {
  Fixture fixture;
  XYLOVANE_REQUIRE(make_fixture(fixture, 9'000));

  auto sweep = [&](std::int32_t cache) {
    xylovane_bridge::SweepConfig config{};
    config.fast_first = 4;
    config.fast_last = 12;
    config.fast_step = 4;
    config.slow_first = 16;
    config.slow_last = 32;
    config.slow_step = 8;
    config.allocation = 0.95;
    config.initial_cash = 100'000.0;
    config.slippage_bps = 1.0;
    config.taker_fee_bps = 0.5;
    config.maker_fee_bps = 0.2;
    config.long_only = 0;
    config.max_combinations = 0;
    config.threads = 2;
    config.latency_feed_ns = 0;
    config.latency_order_ns = 0;
    config.seed = 3;
    config.indicator_cache = cache;
    // REQUIRE returns from the enclosing function, so inside the lambda the
    // checks are CHECKs plus an explicit early return.
    std::vector<double> sharpes;
    const Status started = xylovane_bridge::sweep_start(&fixture.handle, &config);
    XYLOVANE_CHECK(started == Status::ok);
    if (started != Status::ok) return sharpes;
    // Wait for the sweep thread; it is the app's async path in miniature.
    for (int spin = 0; spin < 2'000 && xylovane_bridge::sweep_state() == 1;
         ++spin) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    XYLOVANE_CHECK_EQ(xylovane_bridge::sweep_state(), std::int32_t{2});
    if (xylovane_bridge::sweep_state() != 2) return sharpes;
    const std::int64_t count = xylovane_bridge::sweep_result_count();
    for (std::int64_t i = 0; i < count; ++i) {
      xylovane_bridge::SweepEntry entry{};
      XYLOVANE_CHECK(xylovane_bridge::sweep_entry_at(i, &entry));
      sharpes.push_back(entry.sharpe);
    }
    return sharpes;
  };

  const std::vector<double> plain = sweep(0);
  XYLOVANE_CHECK_EQ(plain.size(), std::size_t{9});
  XYLOVANE_CHECK_EQ(xylovane_bridge::sweep_used_indicator_cache(), std::int32_t{0});
  XYLOVANE_CHECK_EQ(xylovane_bridge::sweep_cached_series(), std::int64_t{0});

  const std::vector<double> cached = sweep(1);
  // Six distinct periods, so six shared columns rather than a pair per cell.
  XYLOVANE_CHECK_EQ(xylovane_bridge::sweep_used_indicator_cache(), std::int32_t{1});
  XYLOVANE_CHECK_EQ(xylovane_bridge::sweep_cached_series(), std::int64_t{6});
  XYLOVANE_CHECK(xylovane_bridge::sweep_cached_bytes() > 0);
  XYLOVANE_REQUIRE(cached.size() == plain.size());
  XYLOVANE_CHECK_EQ(cached, plain);
  XYLOVANE_CHECK(xylovane_bridge::sweep_best_index() >= 0);
}
