// Indicator kernels against naive O(n*period) reference implementations.
//
// The reference code below is deliberately written the slow, obvious way: a
// fresh window scan per output. If the rolling/vectorised kernel and the naive
// definition ever disagree, one of them is wrong and this test says which
// index.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

#include "xylovane/indicators.hpp"
#include "xylovane/rng.hpp"

#include "test_framework.hpp"

namespace {

// Deterministic pseudo market: random walk around 100 with N(0, 1%) steps.
std::vector<double> make_series(std::size_t n, std::uint64_t seed) {
  xylovane::Rng rng(seed);
  std::vector<double> out(n);
  double price = 100.0;
  for (std::size_t i = 0; i < n; ++i) {
    price *= 1.0 + 0.01 * rng.next_normal();
    out[i] = price;
  }
  return out;
}

double naive_mean(const std::vector<double>& v, std::size_t begin, std::size_t end) {
  double sum = 0.0;
  for (std::size_t i = begin; i < end; ++i) sum += v[i];
  return sum / static_cast<double>(end - begin);
}

double naive_stddev(const std::vector<double>& v, std::size_t begin, std::size_t end) {
  const double mean = naive_mean(v, begin, end);
  double acc = 0.0;
  for (std::size_t i = begin; i < end; ++i) {
    const double d = v[i] - mean;
    acc += d * d;
  }
  return std::sqrt(acc / static_cast<double>(end - begin));
}

}  // namespace

XYLOVANE_TEST(sma_matches_naive_definition) {
  constexpr std::size_t n = 5000;
  constexpr std::size_t period = 37;
  const std::vector<double> series = make_series(n, 9001);
  std::vector<double> out(n);

  XYLOVANE_REQUIRE(xylovane::sma(series, period, out));
  for (std::size_t i = 0; i + 1 < period; ++i) {
    XYLOVANE_CHECK(std::isnan(out[i]));
  }
  for (std::size_t i = period - 1; i < n; ++i) {
    XYLOVANE_CHECK_NEAR(out[i], naive_mean(series, i + 1 - period, i + 1), 1e-12);
  }
  // A window sum resync happens at multiples of 4096; check across one.
  XYLOVANE_CHECK_NEAR(out[4200], naive_mean(series, 4200 + 1 - period, 4201), 1e-12);
}

XYLOVANE_TEST(sma_of_constant_is_constant) {
  std::vector<double> series(100, 42.5);
  std::vector<double> out(100);
  XYLOVANE_REQUIRE(xylovane::sma(series, 10, out));
  for (std::size_t i = 9; i < 100; ++i) XYLOVANE_CHECK_EQ(out[i], 42.5);
}

XYLOVANE_TEST(ema_seeds_with_sma_and_follows_recurrence) {
  constexpr std::size_t n = 400;
  constexpr std::size_t period = 12;
  const std::vector<double> series = make_series(n, 7);
  std::vector<double> out(n);

  XYLOVANE_REQUIRE(xylovane::ema(series, period, out));
  const double alpha = 2.0 / (static_cast<double>(period) + 1.0);
  XYLOVANE_CHECK_NEAR(out[period - 1], naive_mean(series, 0, period), 1e-12);

  double state = out[period - 1];
  for (std::size_t i = period; i < n; ++i) {
    state = alpha * series[i] + (1.0 - alpha) * state;
    XYLOVANE_CHECK_NEAR(out[i], state, 1e-12);
  }
}

XYLOVANE_TEST(rolling_stddev_matches_naive_definition) {
  constexpr std::size_t n = 3000;
  constexpr std::size_t period = 20;
  const std::vector<double> series = make_series(n, 424242);
  std::vector<double> out(n);

  XYLOVANE_REQUIRE(xylovane::rolling_stddev(series, period, out));
  for (std::size_t i = period - 1; i < n; ++i) {
    XYLOVANE_CHECK_NEAR(out[i], naive_stddev(series, i + 1 - period, i + 1), 1e-9);
  }
}

XYLOVANE_TEST(rolling_stddev_never_returns_nan_from_rounding) {
  std::vector<double> series(64, 1000.0);
  std::vector<double> out(64);
  XYLOVANE_REQUIRE(xylovane::rolling_stddev(series, 8, out));
  for (std::size_t i = 7; i < 64; ++i) {
    XYLOVANE_CHECK(!std::isnan(out[i]));
    XYLOVANE_CHECK_EQ(out[i], 0.0);
  }
}

XYLOVANE_TEST(bollinger_bands_wrap_the_moving_average) {
  constexpr std::size_t n = 1000;
  const std::vector<double> series = make_series(n, 55);
  std::vector<double> mid(n), upper(n), lower(n);

  XYLOVANE_REQUIRE(xylovane::bollinger(series, {20, 2.0}, mid, upper, lower));
  for (std::size_t i = 19; i < n; ++i) {
    const double sd = naive_stddev(series, i + 1 - 20, i + 1);
    XYLOVANE_CHECK_NEAR(mid[i], naive_mean(series, i + 1 - 20, i + 1), 1e-9);
    XYLOVANE_CHECK_NEAR(upper[i], mid[i] + 2.0 * sd, 2e-9);
    XYLOVANE_CHECK_NEAR(lower[i], mid[i] - 2.0 * sd, 2e-9);
    XYLOVANE_CHECK(upper[i] >= mid[i] && mid[i] >= lower[i]);
  }
}

XYLOVANE_TEST(rsi_saturates_on_one_directional_series) {
  std::vector<double> rising(100);
  std::vector<double> falling(100);
  for (std::size_t i = 0; i < 100; ++i) {
    rising[i] = 100.0 + static_cast<double>(i);
    falling[i] = 200.0 - static_cast<double>(i);
  }
  std::vector<double> out(100);

  XYLOVANE_REQUIRE(xylovane::rsi(rising, 14, out));
  for (std::size_t i = 14; i < 100; ++i) XYLOVANE_CHECK_EQ(out[i], 100.0);

  XYLOVANE_REQUIRE(xylovane::rsi(falling, 14, out));
  for (std::size_t i = 14; i < 100; ++i) XYLOVANE_CHECK_EQ(out[i], 0.0);

  // A flat series has neither gains nor losses.
  std::vector<double> flat(50, 10.0);
  std::vector<double> flat_out(50);
  XYLOVANE_REQUIRE(xylovane::rsi(flat, 5, flat_out));
  XYLOVANE_CHECK_EQ(flat_out[5], 50.0);
  XYLOVANE_CHECK(std::isnan(flat_out[4]));
}

XYLOVANE_TEST(rsi_matches_wilder_recurrence) {
  constexpr std::size_t n = 600;
  constexpr std::size_t period = 14;
  const std::vector<double> series = make_series(n, 31337);
  std::vector<double> out(n);
  XYLOVANE_REQUIRE(xylovane::rsi(series, period, out));

  double gain = 0.0;
  double loss = 0.0;
  for (std::size_t i = 1; i <= period; ++i) {
    const double d = series[i] - series[i - 1];
    if (d > 0.0) gain += d;
    else loss -= d;
  }
  gain /= static_cast<double>(period);
  loss /= static_cast<double>(period);
  for (std::size_t i = period; i < n; ++i) {
    if (i > period) {
      const double d = series[i] - series[i - 1];
      const double up = d > 0.0 ? d : 0.0;
      const double down = d < 0.0 ? -d : 0.0;
      gain = (gain * static_cast<double>(period - 1) + up) / static_cast<double>(period);
      loss = (loss * static_cast<double>(period - 1) + down) / static_cast<double>(period);
    }
    const double rs = gain / loss;
    XYLOVANE_CHECK_NEAR(out[i], 100.0 - 100.0 / (1.0 + rs), 1e-9);
    XYLOVANE_CHECK(out[i] >= 0.0 && out[i] <= 100.0);
  }
}

XYLOVANE_TEST(atr_uses_gaps_and_smooths_wilder) {
  constexpr std::size_t n = 500;
  const std::vector<double> close = make_series(n, 8080);
  std::vector<double> high(n), low(n);
  for (std::size_t i = 0; i < n; ++i) {
    high[i] = close[i] * 1.004;
    low[i] = close[i] * 0.996;
  }
  constexpr std::size_t period = 14;
  std::vector<double> out(n);
  XYLOVANE_REQUIRE(xylovane::atr(high, low, close, period, out));

  auto true_range = [&](std::size_t i) {
    return std::max({high[i] - low[i], std::fabs(high[i] - close[i - 1]),
                     std::fabs(low[i] - close[i - 1])});
  };
  double state = 0.0;
  for (std::size_t i = 1; i <= period; ++i) state += true_range(i);
  state /= static_cast<double>(period);
  XYLOVANE_CHECK_NEAR(out[period], state, 1e-12);
  for (std::size_t i = period + 1; i < n; ++i) {
    state = (state * static_cast<double>(period - 1) + true_range(i)) /
            static_cast<double>(period);
    XYLOVANE_CHECK_NEAR(out[i], state, 1e-12);
  }
  XYLOVANE_CHECK(std::isnan(out[period - 1]));
}

XYLOVANE_TEST(indicator_arguments_are_validated) {
  std::vector<double> series(10, 1.0);
  std::vector<double> short_out(5);
  std::vector<double> out(10);

  XYLOVANE_CHECK(!xylovane::sma(series, 0, out));          // zero period
  XYLOVANE_CHECK(!xylovane::sma(series, 11, out));         // period > size
  XYLOVANE_CHECK(!xylovane::sma(series, 4, short_out));    // size mismatch
  XYLOVANE_CHECK(!xylovane::sma({}, 4, {}));               // empty input
  XYLOVANE_CHECK(!xylovane::rsi(series, 10, out));         // needs n > period
  XYLOVANE_CHECK(!xylovane::bollinger(series, {0, 2.0}, out, out, out));
  XYLOVANE_CHECK(!xylovane::atr(series, short_out, series, 3, out));
  XYLOVANE_CHECK(!xylovane::ema(series, 4, short_out));
}

XYLOVANE_TEST(sum_span_matches_serial_addition) {
  const std::vector<double> series = make_series(10'000, 6);
  double expected = 0.0;
  for (double v : series) expected += v;
  // Different association order (SIMD) allows a few ulp of drift.
  XYLOVANE_CHECK_NEAR(xylovane::sum_span(series), expected, 1e-12);
  XYLOVANE_CHECK_EQ(xylovane::sum_span({}), 0.0);
}
