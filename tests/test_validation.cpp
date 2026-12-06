// Validation: normal distribution helpers, drawdowns, deflated Sharpe and the
// bootstrap. Every expected value here is either a textbook constant or a
// property (monotonicity, ordering, determinism), never a copied number from a
// previous run of this code.
#include <cmath>
#include <cstdint>
#include <vector>

#include "xylovane/validation.hpp"

#include "test_framework.hpp"

namespace {
constexpr double kTolerance = 1e-9;
}

XYLOVANE_TEST(validation_normal_cdf_matches_known_points) {
  using xylovane::normal_cdf;
  XYLOVANE_CHECK_NEAR(normal_cdf(0.0), 0.5, kTolerance);
  XYLOVANE_CHECK_NEAR(normal_cdf(1.959963984540054), 0.975, 1e-12);
  XYLOVANE_CHECK_NEAR(normal_cdf(-1.959963984540054), 0.025, 1e-12);
  XYLOVANE_CHECK_NEAR(normal_cdf(1.0), 0.8413447460685429, 1e-12);
  XYLOVANE_CHECK_NEAR(normal_cdf(3.0), 0.9986501019683699, 1e-12);
}

XYLOVANE_TEST(validation_normal_quantile_inverts_the_cdf) {
  using xylovane::normal_cdf;
  using xylovane::normal_quantile;
  XYLOVANE_CHECK_NEAR(normal_quantile(0.5), 0.0, kTolerance);
  XYLOVANE_CHECK_NEAR(normal_quantile(0.975), 1.959963984540054, 1e-9);
  XYLOVANE_CHECK_NEAR(normal_quantile(0.025), -1.959963984540054, 1e-9);
  for (double x : {-3.0, -1.0, -0.25, 0.25, 1.0, 2.5}) {
    XYLOVANE_CHECK_NEAR(normal_quantile(normal_cdf(x)), x, 1e-9);
  }
  XYLOVANE_CHECK(std::isnan(normal_quantile(0.0)));
  XYLOVANE_CHECK(std::isnan(normal_quantile(1.0)));
}

XYLOVANE_TEST(validation_skewness_and_kurtosis_of_a_symmetric_sample) {
  // A perfectly symmetric set has zero skew and a finite kurtosis; a normal
  // sample sits near 3. The exact value is not asserted (it is sample
  // dependent), the sign and the order of magnitude are.
  std::vector<double> symmetric;
  for (int i = -50; i <= 50; ++i) symmetric.push_back(static_cast<double>(i));
  XYLOVANE_CHECK_NEAR(xylovane::return_skewness(symmetric), 0.0, 1e-12);
  XYLOVANE_CHECK(xylovane::return_kurtosis(symmetric) > 1.0);

  std::vector<double> skewed = {0.0, 0.0, 0.0, 0.0, 0.0, 10.0};
  XYLOVANE_CHECK(xylovane::return_skewness(skewed) > 0.5);
}

XYLOVANE_TEST(validation_drawdown_series_and_maximum_agree) {
  const std::vector<double> equity = {100.0, 120.0, 90.0, 100.0, 60.0, 110.0};
  std::vector<double> drawdowns(equity.size());
  xylovane::drawdown_series(equity, drawdowns);

  XYLOVANE_CHECK_NEAR(drawdowns[0], 0.0, kTolerance);
  XYLOVANE_CHECK_NEAR(drawdowns[1], 0.0, kTolerance);
  XYLOVANE_CHECK_NEAR(drawdowns[2], 0.25, kTolerance);  // 120 -> 90
  XYLOVANE_CHECK_NEAR(drawdowns[4], 0.50, kTolerance);  // 120 -> 60
  XYLOVANE_CHECK_NEAR(xylovane::max_drawdown(equity), 0.5, kTolerance);
  const std::vector<double> rising = {1.0, 2.0, 3.0};
  XYLOVANE_CHECK_NEAR(xylovane::max_drawdown(rising), 0.0, kTolerance);
  const std::vector<double> empty;
  XYLOVANE_CHECK_NEAR(xylovane::max_drawdown(empty), 0.0, kTolerance);
}

XYLOVANE_TEST(validation_deflated_sharpe_falls_as_trials_grow) {
  // The same observed Sharpe is worth less the more combinations were tried.
  const double sharpe = 0.10;  // per-sample, a strong daily figure
  const std::size_t samples = 1000;
  const double single =
      xylovane::deflated_sharpe_ratio(sharpe, samples, 0.0, 3.0, 1);
  const double ten =
      xylovane::deflated_sharpe_ratio(sharpe, samples, 0.0, 3.0, 10);
  const double thousand =
      xylovane::deflated_sharpe_ratio(sharpe, samples, 0.0, 3.0, 1000);

  XYLOVANE_CHECK(single > 0.95);      // one trial at this size is convincing
  XYLOVANE_CHECK(ten <= single);
  XYLOVANE_CHECK(thousand < ten);
  XYLOVANE_CHECK(thousand >= 0.0 && thousand <= 1.0);
  // A zero Sharpe can never clear the bar of many trials.
  XYLOVANE_CHECK(
      xylovane::deflated_sharpe_ratio(0.0, samples, 0.0, 3.0, 1000) < 0.5);
}

XYLOVANE_TEST(validation_bootstrap_is_ordered_and_reproducible) {
  // A sawtooth equity curve with a known drawdown, sampled every minute.
  std::vector<double> equity(2000);
  std::vector<std::int64_t> stamps(2000);
  double value = 100.0;
  for (std::size_t i = 0; i < equity.size(); ++i) {
    // Up for 10, down for 5, at a fixed step: deterministic and varied.
    value *= (i % 15 < 10) ? 1.001 : 0.9975;
    equity[i] = value;
    stamps[i] = static_cast<std::int64_t>(i) * 60'000'000'000ll;
  }
  std::vector<double> scratch(equity.size());

  xylovane::ValidationConfig config;
  config.monte_carlo_paths = 200;
  config.trials = 12;
  const xylovane::ValidationReport first =
      xylovane::validate_curve(equity, stamps, scratch, config);
  const xylovane::ValidationReport second =
      xylovane::validate_curve(equity, stamps, scratch, config);

  XYLOVANE_REQUIRE(first.valid);
  XYLOVANE_CHECK_EQ(first.paths, std::uint32_t{200});
  XYLOVANE_CHECK_EQ(first.trials, std::uint32_t{12});
  XYLOVANE_CHECK(first.drawdown_p50 <= first.drawdown_p95);
  XYLOVANE_CHECK(first.drawdown_p95 <= first.drawdown_p99);
  XYLOVANE_CHECK(first.terminal_p05 <= first.terminal_p50);
  XYLOVANE_CHECK(first.terminal_p50 <= first.terminal_p95);
  XYLOVANE_CHECK(first.deflated_sharpe >= 0.0 && first.deflated_sharpe <= 1.0);
  // Same seed, same path: a report must be reproducible to the last bit.
  XYLOVANE_CHECK_EQ(first.drawdown_p95, second.drawdown_p95);
  XYLOVANE_CHECK_EQ(first.terminal_p05, second.terminal_p05);
  XYLOVANE_CHECK_EQ(first.deflated_sharpe, second.deflated_sharpe);
}

XYLOVANE_TEST(validation_short_curves_are_refused_not_guessed) {
  std::vector<double> equity = {100.0, 101.0};
  std::vector<std::int64_t> stamps = {0, 1};
  std::vector<double> scratch(2);
  const xylovane::ValidationReport report =
      xylovane::validate_curve(equity, stamps, scratch);
  XYLOVANE_CHECK(!report.valid);
  XYLOVANE_CHECK_EQ(report.deflated_sharpe, 0.0);

  // Scratch too small is a refusal too, not an overflow.
  std::vector<double> big_equity(100, 100.0);
  std::vector<std::int64_t> big_stamps(100, 0);
  std::vector<double> tiny(1);
  XYLOVANE_CHECK(!xylovane::validate_curve(big_equity, big_stamps, tiny).valid);
}
