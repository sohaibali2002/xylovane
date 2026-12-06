// Statistical validation: implementation.
#include "xylovane/validation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace xylovane {
namespace {

// Euler-Mascheroni constant, from the deflated Sharpe formula.
constexpr double kEulerGamma = 0.5772156649015328606;

// sqrt(2*pi), for the normal density in the Halley correction.
constexpr double kSqrtTwoPi = 2.5066282746310005024;

// The bootstrap keeps its per-path summaries in these fixed arrays, so the
// analysis never allocates. 4096 paths is four times the default; a caller
// asking for more is clamped and told so by `paths` in the report.
constexpr std::size_t kMaxPaths = 4096;

// splitmix64: one multiply-add per draw, period 2^64, good enough for a
// bootstrap and trivially reproducible from the seed.
struct Rng {
  std::uint64_t state;
  [[nodiscard]] std::uint64_t next() noexcept {
    state += 0x9E3779B97F4A7C15ull;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  // Uniform in [0, bound).
  [[nodiscard]] std::size_t below(std::size_t bound) noexcept {
    return static_cast<std::size_t>(next() % bound);
  }
};

[[nodiscard]] double percentile(const std::array<float, kMaxPaths>& sorted,
                                std::size_t count, double fraction) noexcept {
  if (count == 0) return 0.0;
  double position = fraction * static_cast<double>(count - 1);
  if (position < 0.0) position = 0.0;
  const double upper = std::ceil(position);
  const auto low = static_cast<std::size_t>(position);
  const auto high = static_cast<std::size_t>(upper);
  if (low == high) return sorted[low];
  const double weight = position - static_cast<double>(low);
  return sorted[low] * (1.0 - weight) + sorted[high] * weight;
}

}  // namespace

double normal_cdf(double x) noexcept {
  return 0.5 * std::erfc(-x / std::sqrt(2.0));
}

// Acklam's coefficients, refined with one Halley step. Good to ~1e-15 relative
// in the central region, which is all the deflated Sharpe needs.
double normal_quantile(double p) noexcept {
  if (!(p > 0.0 && p < 1.0)) return std::numeric_limits<double>::quiet_NaN();

  constexpr double a[6] = {-3.969683028665376e+01, 2.209460984245205e+02,
                           -2.759285104469687e+02, 1.383577518672690e+02,
                           -3.066479806614716e+01, 2.506628277459239e+00};
  constexpr double b[5] = {-5.447609879822406e+01, 1.615858368580409e+02,
                           -1.556989798598866e+02, 6.680131188771972e+01,
                           -1.328068155288572e+01};
  constexpr double c[6] = {-7.784894002430293e-03, -3.223964580411365e-01,
                           -2.400758277161838e+00, -2.549732539343734e+00,
                           4.374664141464968e+00, 2.938163982698783e+00};
  constexpr double d[4] = {7.784695709041462e-03, 3.224671290700398e-01,
                           2.445134137142996e+00, 3.754408661907416e+00};

  constexpr double p_low = 0.02425;
  constexpr double p_high = 1.0 - p_low;
  double x = 0.0;

  if (p < p_low) {
    const double q = std::sqrt(-2.0 * std::log(p));
    x = (((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
        ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0);
  } else if (p <= p_high) {
    const double q = p - 0.5;
    const double r = q * q;
    x = (((((a[0] * r + a[1]) * r + a[2]) * r + a[3]) * r + a[4]) * r + a[5]) * q /
        (((((b[0] * r + b[1]) * r + b[2]) * r + b[3]) * r + b[4]) * r + 1.0);
  } else {
    const double q = std::sqrt(-2.0 * std::log(1.0 - p));
    x = -(((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
        ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0);
  }

  // Two Newton-Halley corrections: the rational form is close, this brings it
  // to double precision at the tails, where DSR thresholds live.
  for (int step = 0; step < 2; ++step) {
    const double error = normal_cdf(x) - p;
    const double density = std::exp(-0.5 * x * x) / kSqrtTwoPi;
    if (!(density > 0.0)) break;
    x -= error / (density + 0.5 * x * error);
  }
  return x;
}

double return_skewness(std::span<const double> returns) noexcept {
  const std::size_t n = returns.size();
  if (n < 3) return std::numeric_limits<double>::quiet_NaN();
  double mean = 0.0;
  for (double r : returns) mean += r;
  mean /= static_cast<double>(n);
  double m2 = 0.0;
  double m3 = 0.0;
  for (double r : returns) {
    const double d = r - mean;
    m2 += d * d;
    m3 += d * d * d;
  }
  m2 /= static_cast<double>(n);
  m3 /= static_cast<double>(n);
  if (!(m2 > 0.0)) return std::numeric_limits<double>::quiet_NaN();
  return m3 / std::pow(m2, 1.5);
}

double return_kurtosis(std::span<const double> returns) noexcept {
  const std::size_t n = returns.size();
  if (n < 4) return std::numeric_limits<double>::quiet_NaN();
  double mean = 0.0;
  for (double r : returns) mean += r;
  mean /= static_cast<double>(n);
  double m2 = 0.0;
  double m4 = 0.0;
  for (double r : returns) {
    const double d = r - mean;
    const double d2 = d * d;
    m2 += d2;
    m4 += d2 * d2;
  }
  m2 /= static_cast<double>(n);
  m4 /= static_cast<double>(n);
  if (!(m2 > 0.0)) return std::numeric_limits<double>::quiet_NaN();
  return m4 / (m2 * m2);  // non-excess: a normal sample sits near 3
}

double sharpe_per_sample(std::span<const double> returns) noexcept {
  const std::size_t n = returns.size();
  if (n < 2) return std::numeric_limits<double>::quiet_NaN();
  double mean = 0.0;
  for (double r : returns) mean += r;
  mean /= static_cast<double>(n);
  double variance = 0.0;
  for (double r : returns) {
    const double d = r - mean;
    variance += d * d;
  }
  variance /= static_cast<double>(n - 1);
  if (!(variance > 0.0)) return std::numeric_limits<double>::quiet_NaN();
  return mean / std::sqrt(variance);
}

double deflated_sharpe_ratio(double sharpe, std::size_t samples, double skew,
                             double kurtosis, std::uint32_t trials) noexcept {
  if (samples < 3 || std::isnan(sharpe) || std::isnan(skew) || std::isnan(kurtosis)) {
    return 0.0;
  }
  const double n = static_cast<double>(samples);
  const std::uint32_t trials_effective = trials == 0 ? 1 : trials;
  const double n_trials = static_cast<double>(trials_effective);

  // Expected maximum of `trials` independent zero-mean Sharpe estimates. The
  // variance of a per-sample Sharpe estimate is ~1/(n-1); the two quantile
  // terms are the extreme-value approximation of the maximum of n draws.
  // With a single trial there is no selection to deflate: the expected maximum
  // of one draw is the draw itself, so the correction term is zero. (The
  // general formula would ask for the 0-quantile, which does not exist.)
  const double variance = 1.0 / (n - 1.0);
  const double expected_max =
      trials_effective <= 1
          ? 0.0
          : std::sqrt(variance) *
                ((1.0 - kEulerGamma) * normal_quantile(1.0 - 1.0 / n_trials) +
                 kEulerGamma *
                     normal_quantile(1.0 - 1.0 / (n_trials * std::exp(1.0))));

  // The standard error of the Sharpe ratio under non-normal returns.
  double denominator = 1.0 - skew * sharpe + (kurtosis - 1.0) / 4.0 * sharpe * sharpe;
  if (!(denominator > 0.0)) denominator = std::numeric_limits<double>::min();

  const double z = (sharpe - expected_max) * std::sqrt(n - 1.0) / std::sqrt(denominator);
  return normal_cdf(z);
}

void drawdown_series(std::span<const double> equity, std::span<double> out) noexcept {
  if (out.size() != equity.size()) return;
  double peak = equity.empty() ? 0.0 : equity[0];
  for (std::size_t i = 0; i < equity.size(); ++i) {
    if (equity[i] > peak) peak = equity[i];
    out[i] = peak > 0.0 ? (peak - equity[i]) / peak : 0.0;
  }
}

double max_drawdown(std::span<const double> equity) noexcept {
  if (equity.empty()) return 0.0;
  double peak = equity[0];
  double worst = 0.0;
  for (double value : equity) {
    if (value > peak) peak = value;
    if (peak > 0.0) {
      const double drawdown = (peak - value) / peak;
      if (drawdown > worst) worst = drawdown;
    }
  }
  return worst;
}

ValidationReport validate_curve(std::span<const double> equity,
                                 std::span<const std::int64_t> timestamps,
                                 std::span<double> scratch,
                                 const ValidationConfig& config) {
  ValidationReport report;
  if (equity.size() < 3 || scratch.size() < equity.size() ||
      timestamps.size() != equity.size()) {
    return report;
  }

  // Per-sample returns. A non-positive or repeated mark gives a zero return
  // rather than an infinity: the bootstrap must not be fed NaN.
  const std::size_t returns = equity.size() - 1;
  std::span<double> r = scratch.first(returns);
  for (std::size_t i = 1; i < equity.size(); ++i) {
    const double previous = equity[i - 1];
    r[i - 1] = std::fabs(previous) > config.epsilon ? equity[i] / previous - 1.0 : 0.0;
  }

  report.samples = equity.size();
  report.returns = returns;
  report.trials = config.trials == 0 ? 1 : config.trials;
  report.sharpe_per_sample = sharpe_per_sample(r);

  const double skew = return_skewness(r);
  const double kurtosis = return_kurtosis(r);
  // Annualise with samples-per-year implied by the timestamps: (n-1) samples
  // over the span in years. A run of a few days keeps its real horizon.
  const double span_seconds =
      static_cast<double>(timestamps.back() - timestamps.front()) / 1e9;
  const double years = span_seconds / (365.25 * 86400.0);
  if (years > 0.0 && returns > 1) {
    const double samples_per_year = static_cast<double>(returns) / years;
    report.sharpe_annualized =
        report.sharpe_per_sample * std::sqrt(samples_per_year);
  } else {
    report.sharpe_annualized = report.sharpe_per_sample;
  }

  report.deflated_sharpe = deflated_sharpe_ratio(
      report.sharpe_per_sample, returns + 1, skew, kurtosis, report.trials);

  // Expected max is only reported through the DSR call, but a reader wants the
  // number it was compared against; recompute the small expression rather than
  // widen the API of deflated_sharpe_ratio.
  {
    const double n = static_cast<double>(returns + 1);
    const double n_trials = static_cast<double>(report.trials);
    report.expected_max_sharpe =
        report.trials <= 1
            ? 0.0
            : std::sqrt(1.0 / (n - 1.0)) *
                  ((1.0 - kEulerGamma) * normal_quantile(1.0 - 1.0 / n_trials) +
                   kEulerGamma *
                       normal_quantile(1.0 - 1.0 / (n_trials * std::exp(1.0))));
  }

  // Circular block bootstrap. Each path walks `returns` samples; the index
  // wraps, so a block may straddle the end of the series (that is what
  // "circular" means).
  const std::size_t paths =
      std::min<std::size_t>(config.monte_carlo_paths, kMaxPaths);
  const std::size_t block = std::max<std::size_t>(config.block_size, 1);
  std::array<float, kMaxPaths> drawdowns{};
  std::array<float, kMaxPaths> terminals{};
  Rng rng{config.seed};

  for (std::size_t path = 0; path < paths; ++path) {
    double value = 1.0;
    double peak = 1.0;
    double worst = 0.0;
    std::size_t cursor = rng.below(returns);
    std::size_t remaining = 0;
    for (std::size_t t = 0; t < returns; ++t) {
      if (remaining == 0) {
        // Start a new block at a random position.
        cursor = rng.below(returns);
        remaining = block;
      }
      value *= 1.0 + r[cursor];
      cursor = (cursor + 1) % returns;
      --remaining;
      if (value > peak) peak = value;
      const double drawdown = peak > 0.0 ? (peak - value) / peak : 0.0;
      if (drawdown > worst) worst = drawdown;
    }
    drawdowns[path] = static_cast<float>(worst);
    terminals[path] = static_cast<float>(value - 1.0);
  }

  report.paths = static_cast<std::uint32_t>(paths);
  report.valid = paths > 0 && !std::isnan(report.sharpe_per_sample);

  std::array<float, kMaxPaths> sorted_dd = drawdowns;
  std::array<float, kMaxPaths> sorted_terminal = terminals;
  std::sort(sorted_dd.begin(), sorted_dd.begin() + static_cast<std::ptrdiff_t>(paths));
  std::sort(sorted_terminal.begin(),
            sorted_terminal.begin() + static_cast<std::ptrdiff_t>(paths));
  report.drawdown_p50 = percentile(sorted_dd, paths, 0.50);
  report.drawdown_p95 = percentile(sorted_dd, paths, 0.95);
  report.drawdown_p99 = percentile(sorted_dd, paths, 0.99);
  report.terminal_p05 = percentile(sorted_terminal, paths, 0.05);
  report.terminal_p50 = percentile(sorted_terminal, paths, 0.50);
  report.terminal_p95 = percentile(sorted_terminal, paths, 0.95);
  return report;
}

}  // namespace xylovane
