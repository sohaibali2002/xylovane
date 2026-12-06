# Indicators reference

Header: `include/xylovane/indicators.hpp` · implementation: `src/indicators.cpp`

Six kernels over contiguous `double` columns. Each reads a
`std::span<const double>` (usually a view into a mapped dataset), writes into a
caller-owned span of the same length, allocates nothing and returns `false`
instead of touching invalid memory.

## Warm-up

`out[i]` is `NaN` for every index where the indicator has not yet seen enough
data. A strategy that forgets the check gets a NaN rather than a plausible zero.

## Functions

| Function | Valid from | Formula |
|---|---|---|
| `sma(in, period, out)` | `i = period-1` | arithmetic mean of the window |
| `ema(in, period, out)` | `i = period-1` | `alpha = 2/(period+1)`, seeded with the SMA of the first window |
| `rolling_stddev(in, period, out)` | `i = period-1` | population standard deviation (`1/N`) |
| `bollinger(in, config, middle, upper, lower)` | `i = period-1` | `middle = sma`, `upper/lower = middle ± k·σ` |
| `rsi(in, period, out)` | `i = period` | Wilder's smoothing; 100 when the window has no losses, 50 when flat |
| `atr(high, low, close, period, out)` | `i = period` | Wilder-smoothed true range, `TR = max(h-l, \|h-pc\|, \|l-pc\|)` |

```cpp
struct BollingerConfig {
  std::size_t period = 20;
  double k = 2.0;
};
```

`sum_span(span)` exposes the reduction the kernels use and is what the tests
compare against serial addition.

## Argument rules

Every function returns `false` when `period == 0`, when `period` exceeds the
length, when output and input lengths differ, or (RSI/ATR) when there are not
more than `period` samples. `bollinger` additionally requires `k >= 0` and three
output spans of the input length.

## Numerics

- Rolling sums add the new sample and subtract the one leaving the window; every
  4096 steps the window is re-summed from scratch to bound floating-point drift
  (visible in `sma` and `rolling_stddev`).
- Variance is `E[x²] − E[x]²` and is clamped at zero: an all-identical window can
  otherwise produce a tiny negative value through rounding.
- The translation unit is **not** compiled with `-ffast-math`.
- On Apple Silicon the window reductions dispatch to Accelerate `vDSP_sveD`
  (macOS arm64) or NEON intrinsics; elsewhere a serial loop is used. The SIMD
  paths group additions differently, so results can differ in the last bits from
  the portable path. **Not verified:** the Accelerate and NEON branches have not
  been compiled or run on Apple hardware in this repository; only the portable
  path is exercised by CI here.

## Accuracy

`tests/test_indicators.cpp` compares every kernel against a naive
`O(n·period)` reference on a 3000–5000 sample random walk: SMA and EMA to
`1e-12` relative, rolling standard deviation and Bollinger bands to `1e-9`, RSI
and ATR to `1e-9`, and checks saturation cases (monotonic series, flat series,
constant windows) exactly.
