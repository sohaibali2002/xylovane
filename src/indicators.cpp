// Indicator kernels: portable fallback plus the Apple Silicon dispatch.
//
// This translation unit is deliberately NOT built with -ffast-math. The
// indicator values feed strategy decisions and the README quotes accuracy
// numbers, so reassociation and flush-to-zero stay out of it.
#include "xylovane/indicators.hpp"

#include <cmath>
#include <cstddef>
#include <limits>

#include "xylovane/platform.hpp"

#if XYLOVANE_HAS_ACCELERATE
#  include <Accelerate/Accelerate.h>
#endif
#if XYLOVANE_HAS_NEON
#  include <arm_neon.h>
#endif

namespace xylovane {
namespace {

// Recompute a rolling window sum from scratch every this many steps. Bounds
// the floating-point drift of the add/subtract rolling update (a sum of a
// million 100.0 values loses ~1e-10 relative per step otherwise) and gives the
// SIMD reduction something to do on long runs.
inline constexpr std::size_t kResyncInterval = 4096;

double sum_portable(const double* XYLOVANE_RESTRICT p, std::size_t n) noexcept {
  double total = 0.0;
  for (std::size_t i = 0; i < n; ++i) total += p[i];
  return total;
}

#if XYLOVANE_HAS_ACCELERATE
double sum_accelerate(const double* p, std::size_t n) noexcept {
  double total = 0.0;
  vDSP_sveD(p, 1, &total, static_cast<vDSP_Length>(n));
  return total;
}
#elif XYLOVANE_HAS_NEON
// Two accumulators instead of one: the second hides the FADD latency on
// Apple cores, which retire two FP adds per cycle.
double sum_neon(const double* p, std::size_t n) noexcept {
  float64x2_t a0 = vdupq_n_f64(0.0);
  float64x2_t a1 = vdupq_n_f64(0.0);
  std::size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    a0 = vaddq_f64(a0, vld1q_f64(p + i));
    a1 = vaddq_f64(a1, vld1q_f64(p + i + 2));
  }
  for (; i + 2 <= n; i += 2) a0 = vaddq_f64(a0, vld1q_f64(p + i));
  double total = vaddvq_f64(vaddq_f64(a0, a1));
  for (; i < n; ++i) total += p[i];
  return total;
}
#endif

// One entry point for window reductions so the kernels below stay readable.
double window_sum(const double* p, std::size_t n) noexcept {
#if XYLOVANE_HAS_ACCELERATE
  return sum_accelerate(p, n);
#elif XYLOVANE_HAS_NEON
  return sum_neon(p, n);
#else
  return sum_portable(p, n);
#endif
}

// NaN-fill the region of `out` that has no value yet.
void fill_nan(std::span<double> out, std::size_t count) noexcept {
  const std::size_t stop = count < out.size() ? count : out.size();
  for (std::size_t i = 0; i < stop; ++i) out[i] = kIndicatorNaN;
}

// Common argument validation: same length, non-empty, period sane.
bool spans_match(std::span<const double> in, std::span<double> out,
                 std::size_t period) noexcept {
  return period > 0 && in.size() == out.size() && !in.empty() &&
         period <= in.size();
}

}  // namespace

double sum_span(std::span<const double> values) noexcept {
  return values.empty() ? 0.0 : window_sum(values.data(), values.size());
}

bool sma(std::span<const double> in, std::size_t period,
         std::span<double> out) noexcept {
  if (!spans_match(in, out, period)) return false;
  fill_nan(out, period - 1);

  const double inv = 1.0 / static_cast<double>(period);
  double sum = window_sum(in.data(), period);
  out[period - 1] = sum * inv;

  const double* XYLOVANE_RESTRICT p = in.data();
  double* XYLOVANE_RESTRICT o = out.data();
  for (std::size_t i = period; i < in.size(); ++i) {
    sum += p[i] - p[i - period];
    if (XYLOVANE_UNLIKELY((i & (kResyncInterval - 1)) == 0)) {
      sum = window_sum(p + i - period + 1, period);
    }
    o[i] = sum * inv;
  }
  return true;
}

bool ema(std::span<const double> in, std::size_t period,
         std::span<double> out) noexcept {
  if (!spans_match(in, out, period)) return false;
  fill_nan(out, period - 1);

  const double alpha = 2.0 / (static_cast<double>(period) + 1.0);
  const double seed = window_sum(in.data(), period) / static_cast<double>(period);
  out[period - 1] = seed;

  double state = seed;
  for (std::size_t i = period; i < in.size(); ++i) {
    state = alpha * in[i] + (1.0 - alpha) * state;
    out[i] = state;
  }
  return true;
}

bool rolling_stddev(std::span<const double> in, std::size_t period,
                    std::span<double> out) noexcept {
  if (!spans_match(in, out, period)) return false;
  fill_nan(out, period - 1);

  const double n = static_cast<double>(period);
  const double inv_n = 1.0 / n;

  double sum = window_sum(in.data(), period);
  double sum_sq = 0.0;
  for (std::size_t i = 0; i < period; ++i) sum_sq += in[i] * in[i];

  // variance = E[x^2] - E[x]^2; the subtraction can go slightly negative when
  // every sample in the window is identical, so it is clamped at zero.
  auto emit = [&](std::size_t i) {
    const double mean = sum * inv_n;
    double var = sum_sq * inv_n - mean * mean;
    if (var < 0.0) var = 0.0;
    out[i] = std::sqrt(var);
  };
  emit(period - 1);

  for (std::size_t i = period; i < in.size(); ++i) {
    const double add = in[i];
    const double drop = in[i - period];
    sum += add - drop;
    sum_sq += add * add - drop * drop;
    if (XYLOVANE_UNLIKELY((i & (kResyncInterval - 1)) == 0)) {
      sum = window_sum(in.data() + i - period + 1, period);
      sum_sq = 0.0;
      for (std::size_t k = i - period + 1; k <= i; ++k) sum_sq += in[k] * in[k];
    }
    emit(i);
  }
  return true;
}

bool bollinger(std::span<const double> in, const BollingerConfig& config,
               std::span<double> middle, std::span<double> upper,
               std::span<double> lower) noexcept {
  if (config.period == 0 || config.k < 0.0) return false;
  if (middle.size() != in.size() || upper.size() != in.size() ||
      lower.size() != in.size()) {
    return false;
  }
  if (!sma(in, config.period, middle)) return false;
  if (!rolling_stddev(in, config.period, lower)) return false;  // reused as scratch

  for (std::size_t i = 0; i < in.size(); ++i) {
    const double mid = middle[i];
    const double sd = lower[i];
    const double band = config.k * sd;
    upper[i] = mid + band;
    lower[i] = mid - band;
  }
  return true;
}

bool rsi(std::span<const double> in, std::size_t period,
         std::span<double> out) noexcept {
  if (in.size() != out.size() || in.empty() || period == 0 ||
      in.size() <= period) {
    return false;
  }
  fill_nan(out, period);

  double gain = 0.0;
  double loss = 0.0;
  for (std::size_t i = 1; i <= period; ++i) {
    const double diff = in[i] - in[i - 1];
    if (diff > 0.0) gain += diff;
    else loss -= diff;
  }
  gain /= static_cast<double>(period);
  loss /= static_cast<double>(period);

  auto value = [](double avg_gain, double avg_loss) {
    if (avg_loss <= 0.0) return avg_gain > 0.0 ? 100.0 : 50.0;
    const double rs = avg_gain / avg_loss;
    return 100.0 - 100.0 / (1.0 + rs);
  };

  out[period] = value(gain, loss);
  const double inv_period = 1.0 / static_cast<double>(period);
  for (std::size_t i = period + 1; i < in.size(); ++i) {
    const double diff = in[i] - in[i - 1];
    const double up = diff > 0.0 ? diff : 0.0;
    const double down = diff < 0.0 ? -diff : 0.0;
    gain = (gain * (static_cast<double>(period) - 1.0) + up) * inv_period;
    loss = (loss * (static_cast<double>(period) - 1.0) + down) * inv_period;
    out[i] = value(gain, loss);
  }
  return true;
}

bool atr(std::span<const double> high, std::span<const double> low,
         std::span<const double> close, std::size_t period,
         std::span<double> out) noexcept {
  const std::size_t n = high.size();
  if (n == 0 || low.size() != n || close.size() != n || out.size() != n) {
    return false;
  }
  if (period == 0 || n <= period) return false;
  fill_nan(out, period);

  auto true_range = [&](std::size_t i) {
    const double prev_close = close[i - 1];
    const double hl = high[i] - low[i];
    const double hc = std::fabs(high[i] - prev_close);
    const double lc = std::fabs(low[i] - prev_close);
    double tr = hl > hc ? hl : hc;
    if (lc > tr) tr = lc;
    return tr;
  };

  double state = 0.0;
  for (std::size_t i = 1; i <= period; ++i) state += true_range(i);
  state /= static_cast<double>(period);
  out[period] = state;

  const double p = static_cast<double>(period);
  for (std::size_t i = period + 1; i < n; ++i) {
    state = (state * (p - 1.0) + true_range(i)) / p;
    out[i] = state;
  }
  return true;
}

}  // namespace xylovane
