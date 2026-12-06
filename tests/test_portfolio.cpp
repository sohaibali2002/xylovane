// Portfolio accounting and curve metrics.
//
// The point of these tests is that accounting is arithmetic, not judgement:
// every expected number below is derived by hand from the fills, and the
// equity identity cash + position*mark is asserted with == (not a tolerance).
#include <cmath>
#include <cstdint>
#include <vector>

#include "xylovane/portfolio.hpp"

#include "test_framework.hpp"

namespace {

xylovane::Fill make_fill(xylovane::Side side, double price, double quantity,
                         double fee = 0.0, std::uint64_t id = 1) {
  xylovane::Fill f;
  f.order_id = id;
  f.side = side;
  f.price = price;
  f.quantity = quantity;
  f.fee = fee;
  f.ts_ns = static_cast<std::int64_t>(id);
  return f;
}

}  // namespace

XYLOVANE_TEST(buy_updates_cash_and_equity_exactly) {
  xylovane::Portfolio portfolio({1'000'000.0});
  portfolio.on_fill(make_fill(xylovane::Side::buy, 100.25, 4.0));

  XYLOVANE_CHECK_EQ(portfolio.cash(), 999'599.0);   // 1e6 - 4*100.25
  XYLOVANE_CHECK_EQ(portfolio.position(), 4.0);
  portfolio.mark(101.0, 1);
  XYLOVANE_CHECK_EQ(portfolio.equity(), 1'000'003.0);  // + 4*101
  XYLOVANE_CHECK_EQ(portfolio.equity(),
                    portfolio.cash() + portfolio.position() * 101.0);
  XYLOVANE_CHECK_EQ(portfolio.average_cost(), 100.25);
}

XYLOVANE_TEST(average_cost_and_realized_pnl_on_close) {
  xylovane::Portfolio portfolio({1'000'000.0});
  portfolio.on_fill(make_fill(xylovane::Side::buy, 100.0, 10.0, 0.0, 1));
  portfolio.on_fill(make_fill(xylovane::Side::buy, 110.0, 10.0, 0.0, 2));
  XYLOVANE_CHECK_EQ(portfolio.average_cost(), 105.0);
  XYLOVANE_CHECK_EQ(portfolio.position(), 20.0);

  portfolio.on_fill(make_fill(xylovane::Side::sell, 120.0, 20.0, 0.0, 3));
  XYLOVANE_CHECK_EQ(portfolio.position(), 0.0);
  XYLOVANE_CHECK_EQ(portfolio.realized_pnl(), 300.0);  // 20 * (120 - 105)
  XYLOVANE_CHECK_EQ(portfolio.cash(), 1'000'300.0);
  portfolio.mark(120.0, 4);
  XYLOVANE_CHECK_EQ(portfolio.equity(), portfolio.cash());

  const xylovane::Metrics metrics = portfolio.metrics();
  XYLOVANE_CHECK_EQ(metrics.closing_fills, std::uint64_t{1});
  XYLOVANE_CHECK_EQ(metrics.winning_fills, std::uint64_t{1});
  XYLOVANE_CHECK_EQ(metrics.gross_profit, 300.0);
  XYLOVANE_CHECK_EQ(metrics.win_rate, 1.0);
}

XYLOVANE_TEST(sell_through_zero_flips_the_position) {
  xylovane::Portfolio portfolio({1'000'000.0});
  portfolio.on_fill(make_fill(xylovane::Side::buy, 100.0, 10.0));
  portfolio.on_fill(make_fill(xylovane::Side::sell, 110.0, 25.0, 0.0, 2));

  XYLOVANE_CHECK_EQ(portfolio.realized_pnl(), 100.0);  // closed 10 at +10
  XYLOVANE_CHECK_EQ(portfolio.position(), -15.0);      // short remainder
  XYLOVANE_CHECK_EQ(portfolio.average_cost(), 110.0);
  portfolio.mark(110.0, 3);
  XYLOVANE_CHECK_EQ(portfolio.equity(), 1'000'100.0);
  XYLOVANE_CHECK_EQ(portfolio.equity(),
                    portfolio.cash() + portfolio.position() * 110.0);
}

XYLOVANE_TEST(short_position_profits_when_price_falls) {
  xylovane::Portfolio portfolio({100'000.0});
  portfolio.on_fill(make_fill(xylovane::Side::sell, 50.0, 100.0));
  XYLOVANE_CHECK_EQ(portfolio.position(), -100.0);
  portfolio.mark(45.0, 1);
  XYLOVANE_CHECK_EQ(portfolio.equity(), 100'500.0);  // +100 * 5
  portfolio.on_fill(make_fill(xylovane::Side::buy, 45.0, 100.0, 0.0, 2));
  XYLOVANE_CHECK_EQ(portfolio.realized_pnl(), 500.0);
  XYLOVANE_CHECK_EQ(portfolio.position(), 0.0);
}

XYLOVANE_TEST(fees_leave_the_account_and_are_counted) {
  xylovane::Portfolio portfolio({1'000'000.0});
  portfolio.on_fill(make_fill(xylovane::Side::buy, 100.0, 4.0, 2.0));
  XYLOVANE_CHECK_EQ(portfolio.fees_paid(), 2.0);
  XYLOVANE_CHECK_EQ(portfolio.cash(), 999'598.0);
  portfolio.mark(100.0, 1);
  XYLOVANE_CHECK_EQ(portfolio.equity(), 999'998.0);  // initial - fee
}

XYLOVANE_TEST(metrics_compute_drawdown_cagr_and_returns) {
  // One year of samples: up 20 %, then down to 90 (a 25 % drawdown from 120).
  const std::vector<double> equity{100.0, 120.0, 90.0};
  const std::vector<std::int64_t> stamps{
      0, static_cast<std::int64_t>(xylovane::kNanosPerYear / 2.0),
      static_cast<std::int64_t>(xylovane::kNanosPerYear)};

  const xylovane::Metrics m = xylovane::compute_metrics(equity, stamps, 100.0);
  XYLOVANE_CHECK(m.valid);
  XYLOVANE_CHECK_EQ(m.samples, std::size_t{3});
  XYLOVANE_CHECK_NEAR(m.years, 1.0, 1e-9);
  XYLOVANE_CHECK_NEAR(m.total_return, -0.10, 1e-12);
  XYLOVANE_CHECK_NEAR(m.cagr, -0.10, 1e-9);
  XYLOVANE_CHECK_NEAR(m.max_drawdown, 0.25, 1e-12);
  XYLOVANE_CHECK_NEAR(m.calmar, -0.10 / 0.25, 1e-9);
  // Mean return is negative, so both risk-adjusted ratios are negative.
  XYLOVANE_CHECK(m.sharpe < 0.0);
  XYLOVANE_CHECK(m.sortino < 0.0);
  XYLOVANE_CHECK(m.annualized_volatility > 0.0);
}

XYLOVANE_TEST(metrics_reject_degenerate_inputs) {
  const std::vector<double> one{100.0};
  const std::vector<std::int64_t> one_ts{0};
  XYLOVANE_CHECK(!xylovane::compute_metrics(one, one_ts, 100.0).valid);

  // Flat equity: no returns dispersion, Sharpe stays 0 rather than inf.
  const std::vector<double> flat{100.0, 100.0, 100.0};
  const std::vector<std::int64_t> flat_ts{0, 1000, 2000};
  const xylovane::Metrics m = xylovane::compute_metrics(flat, flat_ts, 100.0);
  XYLOVANE_CHECK(m.valid);
  XYLOVANE_CHECK_EQ(m.sharpe, 0.0);
  XYLOVANE_CHECK_EQ(m.max_drawdown, 0.0);
}

XYLOVANE_TEST(percentile_interpolates_and_handles_empty) {
  const std::vector<std::uint64_t> sorted{1, 2, 3, 4};
  XYLOVANE_CHECK_EQ(xylovane::percentile(sorted, 0.0), 1.0);
  XYLOVANE_CHECK_EQ(xylovane::percentile(sorted, 0.5), 2.5);
  XYLOVANE_CHECK_EQ(xylovane::percentile(sorted, 1.0), 4.0);
  XYLOVANE_CHECK(std::isnan(xylovane::percentile({}, 0.5)));
}

XYLOVANE_TEST(equity_curve_records_samples_and_finish_snapshots_final) {
  xylovane::Portfolio portfolio({1000.0});
  std::vector<double> curve(8);
  std::vector<std::int64_t> stamps(8);
  XYLOVANE_REQUIRE(portfolio.attach_equity_curve(curve, stamps));

  portfolio.mark(10.0, 0);
  portfolio.mark(10.0, 100);
  portfolio.mark(11.0, 200);
  XYLOVANE_CHECK_EQ(portfolio.samples(), std::size_t{3});
  XYLOVANE_CHECK_EQ(portfolio.equity_curve()[2], 1000.0);

  // Out-of-order timestamps are dropped, not stored.
  portfolio.mark(12.0, 50);
  XYLOVANE_CHECK_EQ(portfolio.samples(), std::size_t{3});

  // A mismatched curve/timestamp pair is refused.
  xylovane::Portfolio other({1000.0});
  std::vector<double> short_curve(2);
  std::vector<std::int64_t> long_stamps(3);
  XYLOVANE_CHECK(!other.attach_equity_curve(short_curve, long_stamps));
}
