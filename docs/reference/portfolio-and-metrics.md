# Portfolio and metrics reference

Header: `include/xylovane/portfolio.hpp` · implementation: `src/portfolio.cpp`

Average-cost accounting for one signed position per run, plus the risk metrics
computed from the equity curve. No rounding anywhere: equity is a pure
arithmetic consequence of the fills, which is what makes the conservation
identity testable exactly.

## Accounting

For every fill, with `s = +1` for a buy and `-1` for a sell:

```
cash    -= s * quantity * price + fee
equity   = cash + position * mark_price
```

- Adding to a position blends the average cost:
  `avg = (held*avg + qty*price) / (held + qty)`.
- Reducing it realises `closing * (price - avg) * sign(position)` and records one
  closing fill, net of the proportional fee.
- A fill larger than the position flips it: everything is closed, and the
  remainder opens at the fill price.
- Fees leave the account immediately. `realized_pnl()` is gross of fees;
  `fees_paid()` is tracked separately; the win/loss statistics are net.

`equity` is recomputed on every fill and every `mark(price, ts)`. A run ends
holding whatever it holds, marked at the last price; nothing is liquidated.

## `Portfolio`

| Member | Meaning |
|---|---|
| `attach_equity_curve(equity, timestamps)` | Engine-owned sample storage; both spans must match in length |
| `on_fill(fill)` | Apply one execution |
| `mark(price, ts_ns)` | Re-price and append a sample (out-of-order timestamps are dropped) |
| `finish()` | Rewrite the last sample with the true final equity |
| `metrics()` | `Metrics` for the run |
| `equity_curve()` | The recorded samples |

## `Metrics`

| Field | Definition |
|---|---|
| `valid` | At least two samples, positive equity |
| `annualised` | `years >= 1/365`; annualised fields are only filled when true |
| `total_return` | `last/first - 1` |
| `cagr` | `(last/first)^(1/years) - 1` |
| `annualized_volatility` | sample standard deviation of per-sample returns × √(steps/year) |
| `sharpe` | mean return / standard deviation × √(steps/year), zero risk-free rate |
| `sortino` | mean return / downside deviation (population, below 0) × √(steps/year) |
| `max_drawdown` | largest `1 - equity/peak`, as a positive fraction |
| `calmar` | `cagr / max_drawdown` |
| `realized_pnl`, `fees_paid` | Gross realised PnL and total fees |
| `fills`, `closing_fills`, `winning_fills`, `losing_fills` | Fill counts |
| `gross_profit`, `gross_loss` | Sum of net winning / losing closing fills |
| `win_rate` | `winning_fills / closing_fills` |
| `profit_factor` | `gross_profit / gross_loss` (infinity when there are no losses) |

`years` is `(last_ts - first_ts) / 365 days` in nanoseconds.

### What the annualisation rule means

A 30-minute tick run spans 0.00006 years. Annualising its Sharpe or CAGR
produces a number, but not an informative one, so `annualised` is false and the
CLI prints `n/a` instead. Daily or intraday bar runs of at least a day are
annualised normally. Annualising per-event tick returns multiplies the sample
count by √(events/year); even when flagged, treat tick Sharpe as a shape
statistic, not a forecast.

## `compute_metrics`

```cpp
Metrics compute_metrics(std::span<const double> equity,
                        std::span<const std::int64_t> timestamps,
                        double initial_cash) noexcept;
```

The curve maths without a portfolio, used by tests and available to the bridge.
Trade statistics are left at zero.

## `percentile`

```cpp
double percentile(std::span<const std::uint64_t> sorted, double q) noexcept;
```

Linear interpolation on a sorted span; `NaN` when empty. Used for the latency
report.

## Tests

`tests/test_portfolio.cpp` asserts the cash/equity identity with `==` on exact
binary values, average-cost and flip arithmetic by hand, fee handling, drawdown
and CAGR on a known curve, and the degenerate cases (one sample, flat equity,
mismatched curve storage).
