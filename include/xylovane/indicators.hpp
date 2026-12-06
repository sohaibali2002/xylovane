// Vectorised indicator kernels over mapped columns.
//
// Every function reads a std::span<const double> that can point straight into
// a Xylovane mapping and writes into a caller-owned span of the same length.
// Nothing allocates, nothing copies the input, and the output span is usually
// an arena claim that lives for the whole run.
//
// On Apple Silicon the same functions dispatch to Accelerate (vDSP) or NEON
// intrinsics for the window sums; everywhere else an auto-vectorisable C++23
// loop with __restrict__ pointers produces the same results to within the last
// bit of the double (the SIMD path groups additions differently). The fallback
// is what the Linux CI host compiles and what the reference numbers in the
// README were measured with; the Apple path is compile-guarded only.
//
// Warm-up convention: out[i] is NaN for every index where the indicator has
// not yet seen `period` samples. A strategy that forgets the check sees a NaN,
// not a plausible-looking zero.
#pragma once

#include <cstddef>
#include <limits>
#include <span>

namespace xylovane {

struct BollingerConfig {
  std::size_t period = 20;
  double k = 2.0;  // band width in standard deviations
};

// all functions are idempotent with respect to their inputs and safe to call
// with unmapped / empty spans; they return false rather than touching memory.

// out[i] = mean(in[i-period+1 .. i]), valid from i = period-1.
bool sma(std::span<const double> in, std::size_t period,
         std::span<double> out) noexcept;

// out[i] = alpha*in[i] + (1-alpha)*out[i-1], alpha = 2/(period+1); seeded with
// the SMA of the first `period` samples, so out[period-1] equals that SMA.
bool ema(std::span<const double> in, std::size_t period,
         std::span<double> out) noexcept;

// Population standard deviation (divide by N) of the same window as sma().
bool rolling_stddev(std::span<const double> in, std::size_t period,
                    std::span<double> out) noexcept;

// middle = sma(period); upper/lower = middle ± k*rolling_stddev(period).
bool bollinger(std::span<const double> in, const BollingerConfig& config,
               std::span<double> middle, std::span<double> upper,
               std::span<double> lower) noexcept;

// Wilder's RSI. out[i] valid from i = period (the first `period` changes seed
// the average gain/loss). A window with no losses gives 100; a window with no
// movement at all gives 50.
bool rsi(std::span<const double> in, std::size_t period,
         std::span<double> out) noexcept;

// Wilder-smoothed Average True Range. True range is
// max(high-low, |high-prev_close|, |low-prev_close|); out[i] valid from
// i = period.
bool atr(std::span<const double> high, std::span<const double> low,
         std::span<const double> close, std::size_t period,
         std::span<double> out) noexcept;

// Exposed for tests and benchmarks: the reduction the kernels use for window
// seeds. Deterministic serial order on the portable path, NEON/vDSP on Apple.
double sum_span(std::span<const double> values) noexcept;

inline constexpr double kIndicatorNaN =
    std::numeric_limits<double>::quiet_NaN();

}  // namespace xylovane
