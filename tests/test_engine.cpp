// Execution engine: latency, matching, order types, and the two run loops.
//
// The engine is driven directly with hand-built market events, so every
// assertion is a statement about a timestamp and a price we chose — not about
// whatever a random generator produced.
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

#include "xylovane/engine.hpp"
#include "xylovane/indicators.hpp"
#include "xylovane/strategies.hpp"
#include "xylovane/synthetic.hpp"

#include "test_framework.hpp"

namespace {

using xylovane::ExecutionConfig;
using xylovane::ExecutionEngine;
using xylovane::MarketEvent;
using xylovane::OrderRequest;
using xylovane::OrderStatus;
using xylovane::OrderType;
using xylovane::RunMode;
using xylovane::Side;

// Owns the buffers an ExecutionEngine borrows, plus the engine itself.
struct Rig {
  ExecutionConfig config;
  std::vector<double> curve = std::vector<double>(32);
  std::vector<std::int64_t> stamps = std::vector<std::int64_t>(32);
  std::vector<xylovane::OrderState> orders = std::vector<xylovane::OrderState>(64);
  std::vector<std::uint64_t> latency = std::vector<std::uint64_t>(32);
  std::unique_ptr<ExecutionEngine> engine;

  explicit Rig(ExecutionConfig cfg = {}, RunMode mode = RunMode::ticks)
      : config(cfg) {
    config.feed_latency_ns = 0;
    engine = std::make_unique<ExecutionEngine>(config, mode, curve, stamps,
                                               orders, latency);
  }

  void quote(std::int64_t ts, double bid, double bid_size, double ask,
             double ask_size) {
    if (bid > 0.0) {
      MarketEvent e;
      e.ts_ns = ts;
      e.kind = 2;
      e.side = -1;
      e.quote_price = bid;
      e.quote_size = bid_size;
      e.price = bid;
      engine->on_event(e, ts);
    }
    if (ask > 0.0) {
      MarketEvent e;
      e.ts_ns = ts;
      e.kind = 2;
      e.side = 1;
      e.quote_price = ask;
      e.quote_size = ask_size;
      e.price = ask;
      engine->on_event(e, ts);
    }
  }

  void trade(std::int64_t ts, double price, double size, int8_t side = 1) {
    MarketEvent e;
    e.ts_ns = ts;
    e.kind = 1;
    e.price = price;
    e.volume = size;
    e.side = side;
    engine->on_event(e, ts);
  }
};

OrderRequest market(Side side, double quantity) {
  OrderRequest r;
  r.side = side;
  r.type = OrderType::market;
  r.quantity = quantity;
  return r;
}

OrderRequest limit(Side side, double price, double quantity,
                   OrderType type = OrderType::limit) {
  OrderRequest r;
  r.side = side;
  r.type = type;
  r.price = price;
  r.quantity = quantity;
  return r;
}

}  // namespace

XYLOVANE_TEST(engine_rejects_invalid_configuration) {
  ExecutionConfig bad;
  bad.order_slots = 3;  // not a power of two
  std::vector<double> curve(4);
  std::vector<std::int64_t> stamps(4);
  std::vector<xylovane::OrderState> orders(3);  // the buffer, not just the config
  std::vector<std::uint64_t> latency(4);
  ExecutionEngine engine(bad, RunMode::ticks, curve, stamps, orders, latency);
  XYLOVANE_CHECK(!engine.valid());
  XYLOVANE_CHECK_EQ(engine.submit(market(Side::buy, 1.0), 0), std::uint64_t{0});

  ExecutionConfig negative;
  negative.order_latency_ns = -1;
  ExecutionEngine other(negative, RunMode::ticks, curve, stamps, orders, latency);
  XYLOVANE_CHECK(!other.valid());
}

XYLOVANE_TEST(order_fills_only_after_its_latency_has_elapsed) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 100;
  Rig rig(cfg);
  rig.quote(0, 99.0, 1'000.0, 100.0, 1'000.0);

  const std::uint64_t id = rig.engine->submit(market(Side::buy, 10.0), 0);
  XYLOVANE_REQUIRE(id != 0);

  rig.trade(50, 100.0, 1.0);
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{0});
  XYLOVANE_CHECK_EQ(rig.engine->portfolio().position(), 0.0);

  rig.trade(150, 100.0, 1.0);
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{1});
  XYLOVANE_CHECK_EQ(rig.engine->portfolio().position(), 10.0);
  const xylovane::OrderState* state = rig.engine->order(id);
  XYLOVANE_REQUIRE(state != nullptr);
  XYLOVANE_CHECK(state->status == OrderStatus::filled);
  XYLOVANE_CHECK_EQ(state->average_price, 100.0);

  const auto samples = rig.engine->latency_samples();
  XYLOVANE_REQUIRE(samples.size() == 1);
  XYLOVANE_CHECK_EQ(samples[0], std::uint64_t{150});  // 150 - 0
  XYLOVANE_CHECK_EQ(rig.engine->invariant_violations(), std::uint64_t{0});
}

XYLOVANE_TEST(market_order_takes_available_depth_then_cancels_remainder) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 0;
  Rig rig(cfg);
  rig.quote(0, 99.0, 1'000.0, 100.0, 3.0);

  const std::uint64_t id = rig.engine->submit(market(Side::buy, 10.0), 0);
  // A bid-only quote at t = 10 releases the order; the ask holds 3 units.
  rig.quote(10, 98.5, 1'000.0, 0.0, 0.0);

  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{1});
  XYLOVANE_CHECK_EQ(rig.engine->partial_fills(), std::uint64_t{1});
  XYLOVANE_CHECK_EQ(rig.engine->portfolio().position(), 3.0);  // thin book
  XYLOVANE_CHECK_EQ(rig.engine->book().ask_size(), 0.0);

  const xylovane::OrderState* state = rig.engine->order(id);
  XYLOVANE_REQUIRE(state != nullptr);
  XYLOVANE_CHECK(state->status == OrderStatus::cancelled);
  XYLOVANE_CHECK_EQ(rig.engine->orders_cancelled(), std::uint64_t{1});
  XYLOVANE_CHECK_EQ(rig.engine->invariant_violations(), std::uint64_t{0});
}

XYLOVANE_TEST(resting_limit_fills_at_its_price_as_maker) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 0;
  cfg.maker_fee_bps = 5.0;
  Rig rig(cfg);
  rig.quote(0, 99.0, 1'000.0, 101.0, 1'000.0);

  const std::uint64_t id = rig.engine->submit(limit(Side::buy, 100.0, 5.0), 0);
  XYLOVANE_REQUIRE(id != 0);
  // Ask is still above the limit: the order must rest.
  rig.quote(100, 98.5, 1'000.0, 100.5, 1'000.0);
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{0});
  XYLOVANE_CHECK_EQ(rig.engine->resting_orders(), std::size_t{1});

  // Ask trades down through the limit: maker fill at 100, fee 5 bps.
  rig.quote(200, 98.0, 1'000.0, 99.5, 10.0);
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{1});
  const xylovane::OrderState* state = rig.engine->order(id);
  XYLOVANE_REQUIRE(state != nullptr);
  XYLOVANE_CHECK(state->status == OrderStatus::filled);
  XYLOVANE_CHECK_EQ(state->average_price, 100.0);
  XYLOVANE_CHECK_NEAR(state->fee_paid, 100.0 * 5.0 * 5.0 / 10'000.0, 1e-12);
  XYLOVANE_CHECK_EQ(rig.engine->resting_orders(), std::size_t{0});
}

XYLOVANE_TEST(fill_or_kill_is_refused_when_depth_is_short) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 0;
  Rig rig(cfg);
  rig.quote(0, 99.0, 1'000.0, 100.0, 2.0);

  const std::uint64_t id =
      rig.engine->submit(limit(Side::buy, 101.0, 5.0, OrderType::fok), 0);
  XYLOVANE_REQUIRE(id != 0);
  rig.trade(10, 100.0, 0.1);
  const xylovane::OrderState* state = rig.engine->order(id);
  XYLOVANE_REQUIRE(state != nullptr);
  XYLOVANE_CHECK(state->status == OrderStatus::rejected);
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{0});
  XYLOVANE_CHECK_EQ(rig.engine->portfolio().position(), 0.0);
}

XYLOVANE_TEST(ioc_that_does_not_cross_is_cancelled) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 0;
  Rig rig(cfg);
  rig.quote(0, 99.0, 1'000.0, 100.0, 1'000.0);

  const std::uint64_t id =
      rig.engine->submit(limit(Side::buy, 95.0, 5.0, OrderType::ioc), 0);
  rig.trade(10, 100.0, 0.1);
  const xylovane::OrderState* state = rig.engine->order(id);
  XYLOVANE_REQUIRE(state != nullptr);
  XYLOVANE_CHECK(state->status == OrderStatus::cancelled);
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{0});
}

XYLOVANE_TEST(stop_order_triggers_and_executes_as_market) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 0;
  Rig rig(cfg);
  rig.quote(0, 99.0, 1'000.0, 100.0, 1'000.0);

  OrderRequest stop;
  stop.side = Side::sell;
  stop.type = OrderType::stop;
  stop.quantity = 4.0;
  stop.price = 95.0;
  const std::uint64_t id = rig.engine->submit(stop, 0);
  XYLOVANE_REQUIRE(id != 0);

  rig.trade(10, 97.0, 1.0);  // not touched yet
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{0});

  rig.trade(20, 94.5, 1.0, -1);  // trigger
  XYLOVANE_CHECK_EQ(rig.engine->fills(), std::uint64_t{1});
  const xylovane::OrderState* state = rig.engine->order(id);
  XYLOVANE_REQUIRE(state != nullptr);
  XYLOVANE_CHECK(state->status == OrderStatus::filled);
  XYLOVANE_CHECK_EQ(rig.engine->portfolio().position(), -4.0);
  // Sells hit the bid (99), never the ask.
  XYLOVANE_CHECK_EQ(state->average_price, 99.0);
}

XYLOVANE_TEST(slippage_and_taker_fees_are_applied) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 0;
  cfg.slippage_bps = 10.0;
  cfg.taker_fee_bps = 2.0;
  Rig rig(cfg);
  rig.quote(0, 99.0, 1'000.0, 100.0, 1'000.0);

  rig.engine->submit(market(Side::buy, 5.0), 0);
  rig.trade(10, 100.0, 0.1);

  const xylovane::OrderState* first = rig.engine->order(1);
  XYLOVANE_REQUIRE(first != nullptr);
  const double expected_price = 100.0 * (1.0 + 10.0 / 10'000.0);
  XYLOVANE_CHECK_NEAR(first->average_price, expected_price, 1e-12);
  XYLOVANE_CHECK_NEAR(first->fee_paid,
                      expected_price * 5.0 * 2.0 / 10'000.0, 1e-12);
  XYLOVANE_CHECK_EQ(rig.engine->invariant_violations(), std::uint64_t{0});
}

XYLOVANE_TEST(orders_that_cannot_be_queued_are_rejected) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 1'000'000;  // nothing arrives during the test
  cfg.order_slots = 8192;
  std::vector<double> curve(8);
  std::vector<std::int64_t> stamps(8);
  std::vector<xylovane::OrderState> orders(8192);
  std::vector<std::uint64_t> latency(8);
  ExecutionEngine engine(cfg, RunMode::ticks, curve, stamps, orders, latency);
  XYLOVANE_REQUIRE(engine.valid());

  std::uint64_t accepted = 0;
  for (std::size_t i = 0; i < ExecutionEngine::kPendingCapacity + 10; ++i) {
    if (engine.submit(market(Side::buy, 1.0), 0) != 0) ++accepted;
  }
  XYLOVANE_CHECK_EQ(accepted, std::uint64_t{ExecutionEngine::kPendingCapacity});
  XYLOVANE_CHECK_EQ(engine.orders_rejected(), std::uint64_t{10});

  // A zero quantity never reaches the queue.
  XYLOVANE_CHECK_EQ(engine.submit(market(Side::buy, 0.0), 0), std::uint64_t{0});
}

XYLOVANE_TEST(latency_jitter_is_deterministic_and_bounded) {
  ExecutionConfig cfg;
  cfg.order_latency_ns = 1000;
  cfg.latency_jitter_ns = 500;
  cfg.latency_seed = 12345;

  auto run_once = [&](std::uint64_t& sample) {
    Rig rig(cfg);
    rig.quote(0, 99.0, 1'000'000.0, 100.0, 1'000'000.0);
    rig.engine->submit(market(Side::buy, 1.0), 0);
    // Events every 10 ns from 1 µs: the fill lands on the first one at or
    // after the jittered arrival time.
    for (std::int64_t t = 1'000; t <= 1'600; t += 10) rig.trade(t, 100.0, 0.1);
    const auto samples = rig.engine->latency_samples();
    XYLOVANE_REQUIRE(samples.size() == 1);
    sample = samples[0];
  };

  std::uint64_t first = 0;
  std::uint64_t second = 0;
  run_once(first);
  run_once(second);
  XYLOVANE_CHECK_EQ(first, second);                 // same seed, same delay
  XYLOVANE_CHECK(first >= std::uint64_t{1'000});    // >= order latency
  XYLOVANE_CHECK(first <= std::uint64_t{1'510});    // <= latency + jitter + tick
}

XYLOVANE_TEST(bars_run_is_deterministic_and_validates_every_invariant) {
  const std::string path = xylovane_test::temp_path("engine-bars");
  xylovane::SyntheticBarsParams params{};
  params.threads = 1;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, 20'000, params).ok);

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  ExecutionConfig cfg;
  cfg.order_latency_ns = 500'000;  // half a millisecond: realistic for bars
  cfg.taker_fee_bps = 1.0;
  cfg.slippage_bps = 2.0;

  xylovane::EmaCrossStrategy first_strategy;
  const xylovane::BacktestResult first =
      xylovane::run_bars(*opened.dataset, first_strategy, cfg);
  XYLOVANE_CHECK(first.ok());
  XYLOVANE_CHECK(first.events == std::uint64_t{20'000});
  XYLOVANE_CHECK(first.fills > 0);
  XYLOVANE_CHECK(first.latency.samples > 0);
  XYLOVANE_CHECK(first.latency.p50_ns >= 500'000.0);
  XYLOVANE_CHECK_EQ(first.invariant_violations, std::uint64_t{0});
  XYLOVANE_CHECK(first.metrics.valid);

  // The ledger identity, exactly as the code defines it:
  //   equity = initial + realised + unrealised - fees
  // where unrealised = position * (mark - average cost).
  auto ledger_equity = [](const xylovane::BacktestResult& r) {
    return r.initial_equity + r.metrics.realized_pnl +
           r.final_position * (r.last_price - r.final_average_cost) - r.fees_paid;
  };
  XYLOVANE_CHECK_NEAR(first.final_equity, ledger_equity(first), 1e-6);

  xylovane::EmaCrossStrategy second_strategy;
  const xylovane::BacktestResult second =
      xylovane::run_bars(*opened.dataset, second_strategy, cfg);
  XYLOVANE_CHECK_EQ(second.final_equity, first.final_equity);
  XYLOVANE_CHECK_EQ(second.fills, first.fills);
  XYLOVANE_CHECK_EQ(second.orders_submitted, first.orders_submitted);

  ::unlink(path.c_str());
}

XYLOVANE_TEST(tick_run_fills_partials_against_the_book) {
  const std::string path = xylovane_test::temp_path("engine-ticks");
  xylovane::SyntheticTicksParams params{};
  params.threads = 1;
  XYLOVANE_REQUIRE(xylovane::generate_ticks(path, 200'000, params).ok);

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());

  ExecutionConfig cfg;
  cfg.order_latency_ns = 100'000;  // 100 µs
  cfg.taker_fee_bps = 0.5;

  xylovane::MeanReversionStrategy strategy;
  const xylovane::BacktestResult result =
      xylovane::run_ticks(*opened.dataset, strategy, cfg);

  XYLOVANE_CHECK(result.ok());
  XYLOVANE_CHECK(result.events == std::uint64_t{200'000});
  XYLOVANE_CHECK(result.invariant_violations == 0);
  XYLOVANE_CHECK(result.fills > 0);
  // Every sample respects the configured hop; the tick spacing sets the rest.
  XYLOVANE_CHECK(result.latency.p50_ns >= 100'000.0);
  XYLOVANE_CHECK(result.metrics.valid);
  // Same ledger identity as the bar run: nothing appears or vanishes in the
  // execution layer.
  XYLOVANE_CHECK_NEAR(
      result.final_equity,
      result.initial_equity + result.metrics.realized_pnl +
          result.final_position * (result.last_price - result.final_average_cost) -
          result.fees_paid,
      1e-6);

  ::unlink(path.c_str());
}
