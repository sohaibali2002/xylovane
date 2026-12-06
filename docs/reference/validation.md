# Validation reference (`validation.hpp`)

Statistics that tell you how much of a backtest result is real and how much is
selection. Everything is pure arithmetic over a curve already in memory; the
only allocation is the caller's scratch span (one return per equity sample).

```cpp
std::vector<double> scratch(curve.size());
xylovane::ValidationConfig config;
config.trials = 35;        // grid size that produced the reported Sharpe
config.monte_carlo_paths = 1000;
auto report = xylovane::validate_curve(curve, stamps, scratch, config);
```

## Deflated Sharpe ratio

The observed per-sample Sharpe is compared against the expected maximum of
`trials` zero-skill Sharpe estimates at that sample size:

```
E[max] ≈ sqrt(1/(n-1)) · [(1-γ)·Φ⁻¹(1-1/N) + γ·Φ⁻¹(1-1/(N·e))]
DSR    = Φ( (SR - E[max]) · sqrt(n-1) / sqrt(1 - skew·SR + ((kurtosis-1)/4)·SR²) )
```

`γ` is the Euler–Mascheroni constant, `skew` and `kurtosis` are the sample's
(plain kurtosis, not excess). `DSR` is a probability in [0, 1]: the chance that
the observed Sharpe is *not* the best of N lucky searches.

- With `trials == 1` there is no selection, and the expected-maximum term is
  exactly zero. The general formula would ask for the 0-quantile, which does not
  exist; that case is handled explicitly rather than left to produce NaN.
- `deflated_sharpe_ratio` returns 0 for samples shorter than 3, NaN inputs, or a
  non-positive denominator. It never returns NaN to a caller.

## Circular block bootstrap

`validate_curve` resamples the per-sample returns in blocks of
`config.block_size`, wrapping at the end (hence "circular"), for
`config.monte_carlo_paths` paths. For each path it tracks the running peak, the
maximum drawdown and the terminal value. Reported percentiles:

| Field | Meaning |
|---|---|
| `drawdown_p50/p95/p99` | Distribution of the maximum drawdown across paths. |
| `terminal_p05/p50/p95` | Distribution of total return across paths. |
| `paths` | Paths actually run; clamped to 4096 (fixed stack arrays, no allocation). |

The seed makes the report reproducible bit for bit. Two runs with the same curve
and seed print identical percentiles — the suite asserts that.

**What it is:** a distribution under resampling of the same returns, preserving
block-length dependence. **What it is not:** an alternative history. It cannot
invent a regime the sample never contained, and it says nothing about the model
that produced the curve.

## Helpers

| Function | Notes |
|---|---|
| `normal_cdf(x)`, `normal_quantile(p)` | Acklam's rational approximation plus two Halley steps; inverse is NaN outside (0, 1). Tested against textbook points and round-tripped. |
| `return_skewness`, `return_kurtosis` | Sample estimators, population moments about the sample mean. |
| `sharpe_per_sample(returns)` | `mean/std`, no annualisation, NaN under two returns or zero variance. |
| `drawdown_series(equity, out)`, `max_drawdown(equity)` | Peak-to-value fractions, positive. |
| `validate_curve(...)` | Refuses (valid == false) a curve under 3 samples, a scratch span that is too small, or a timestamp span of a different size. |

## Reference output

From `xylovane_cli sweep /tmp/xy_final.xylovane --fast 4:20:4 --slow 24:60:6
--mc-paths 300` (200,000 synthetic bars, 35 combinations):

```
  deflated : sharpe -0.000 per sample, DSR 0.016 against 35 trials (expected max 0.005)
  bootstrap: max drawdown p50 21.42 %, p95 37.70 %, p99 45.45 % (300 paths)
             terminal return p05 -30.64 %, p50 -1.86 %, p95 40.08 %
```

Read together: the best of 35 combinations has a per-sample Sharpe of about
zero, `DSR 0.016` says that is indistinguishable from the best of 35 lucky
searches, and the bootstrap puts the median maximum drawdown at 21.42 % for a
strategy whose observed drawdown was 23.72 %. That is the honest reading of a
demo strategy with no edge: a plausible-looking equity curve, and no evidence.

## Not verified

- The bootstrap is validated for ordering, reproducibility and the seed, not
  against an external statistical package.
