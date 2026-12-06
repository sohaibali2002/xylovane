// Statistical validation for a backtest result.
//
// A backtest reports one number - Sharpe, CAGR, whatever - from one path
// through one dataset. This file answers the two questions that number cannot:
//
//   1. Is the best Sharpe of a large grid search distinguishable from the
//      maximum of N random searches? That is the deflated Sharpe ratio (Bailey
//      & Lopez de Prado, 2014): it deflates the observed ratio by the expected
//      maximum of N trials given the sample's skew and kurtosis, and returns a
//      probability rather than a ratio nobody can calibrate.
//
//   2. What would the drawdown have looked like on a different ordering of the
//      same returns? A circular block bootstrap over the per-sample returns
//      produces `paths` alternative equity curves with the same marginal
//      distribution and some of the serial dependence (blocks), and reports the
//      drawdown and terminal-return percentiles. This is a distribution under
//      resampling, not an alternative history: say so when reporting it.
//
// Everything here is pure arithmetic over a curve already in memory: no
// allocation beyond two caller-sized buffers, no locking, no I/O. The RNG is a
// seeded PCG-style generator so a report is reproducible from (seed, curve).
//
// What this does NOT do: it does not make a strategy real. A sample that is too
// short, a market model that is too simple, or a survivorship-biased universe
// will fool these numbers exactly as they fool any others. The CLI prints the
// inputs next to the outputs for that reason.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace xylovane {

struct ValidationConfig {
  // Bootstrap paths. 1000 gives ~3% resolution on a percentile; more paths buy
  // little for the cost.
  std::uint32_t monte_carlo_paths = 1000;
  // Circular block length in samples. Blocks keep short-range dependence in
  // the resampled series; 20 samples is a default, not a law.
  std::uint32_t block_size = 20;
  // Trials that produced the reported Sharpe (grid size, or 1 for a single
  // backtest). This is the number the deflated Sharpe deflates by.
  std::uint32_t trials = 1;
  // Seed for the bootstrap. Same seed + same curve = same report.
  std::uint64_t seed = 0x5EED5EED5EEDull;
  // Returns below this magnitude are treated as flat (timestamps can repeat
  // for ticks inside one microsecond, giving 0/0 on a mark).
  double epsilon = 1e-12;
};

struct ValidationReport {
  bool valid = false;  // false when the curve cannot support the analysis

  std::size_t samples = 0;   // equity samples used
  std::size_t returns = 0;   // returns derived from them
  std::uint32_t paths = 0;   // bootstrap paths actually run
  std::uint32_t trials = 1;

  // Per-sample (not annualised) Sharpe of the input curve, and the annualised
  // figure the run already reported, repeated here so a reader does not have
  // to match numbers across two documents.
  double sharpe_per_sample = 0.0;
  double sharpe_annualized = 0.0;

  // Deflated Sharpe, in [0, 1]: the probability that the observed Sharpe is
  // not the maximum of `trials` zero-skill searches. 0.95 is the usual bar in
  // the literature; it is a threshold, not a guarantee.
  double deflated_sharpe = 0.0;
  // Expected maximum Sharpe of `trials` zero-skill trials at this sample size.
  double expected_max_sharpe = 0.0;

  // Bootstrap distribution of the maximum drawdown (positive fractions).
  double drawdown_p50 = 0.0;
  double drawdown_p95 = 0.0;
  double drawdown_p99 = 0.0;
  // Bootstrap distribution of total return (fraction, not percent).
  double terminal_p05 = 0.0;
  double terminal_p50 = 0.0;
  double terminal_p95 = 0.0;

  // Neighbourhood stability in [0, 1], filled by the sweep (a single backtest
  // has no neighbourhood and leaves it 0 with stability_valid = false).
  double stability = 0.0;
  bool stability_valid = false;
};

// Standard normal CDF and its inverse. Exposed because the deflated Sharpe is
// defined in terms of them and the tests check them against known points.
[[nodiscard]] double normal_cdf(double x) noexcept;
// Inverse CDF for p in (0, 1); returns NaN outside that range. Acklam's
// rational approximation refined with one Halley step (~1e-15 relative).
[[nodiscard]] double normal_quantile(double p) noexcept;

// Skewness and (non-excess) kurtosis of a return series, sample estimators
// (the ones the deflated Sharpe paper uses).
[[nodiscard]] double return_skewness(std::span<const double> returns) noexcept;
[[nodiscard]] double return_kurtosis(std::span<const double> returns) noexcept;

// Per-sample Sharpe from an equity curve: mean(r)/std(r), no annualisation.
// Returns NaN when there are fewer than two returns or zero variance.
[[nodiscard]] double sharpe_per_sample(std::span<const double> returns) noexcept;

// Deflated Sharpe for the given per-sample Sharpe, sample size and trial count.
// `skew` and `kurtosis` are the sample's, non-excess kurtosis.
[[nodiscard]] double deflated_sharpe_ratio(double sharpe, std::size_t samples,
                                           double skew, double kurtosis,
                                           std::uint32_t trials) noexcept;

// Full analysis over an equity curve and its timestamps.
//
// `scratch` must hold `equity.size()` doubles: one return series is built in
// it, then reused. The bootstrap path is generated one sample at a time into a
// second cursor, so the whole analysis is O(samples) memory regardless of
// `paths`.
[[nodiscard]] ValidationReport validate_curve(std::span<const double> equity,
                                              std::span<const std::int64_t> timestamps,
                                              std::span<double> scratch,
                                              const ValidationConfig& config = {});

// Drawdown series helper used by the report and by tests: for every prefix,
// (peak - value) / peak. `out` must be `equity.size()` long.
void drawdown_series(std::span<const double> equity,
                     std::span<double> out) noexcept;

// Largest drawdown of a series in one pass; positive fraction, 0 when the
// series never declines.
[[nodiscard]] double max_drawdown(std::span<const double> equity) noexcept;

}  // namespace xylovane
