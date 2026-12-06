# How to run a backtest and read the report

One task: take a dataset, run a strategy over it through the execution engine,
and understand every line the CLI prints.

## 1. Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## 2. Make a dataset

Bars, one per minute by default:

```sh
./build/xylovane_cli gen bars /tmp/xv.bars1m 1000000
```

```
bars: 1000000 rows · 45.78 MiB · 1 chunks · 4 threads · 0.322 s · 3.11 M rows/s
```

Ticks are 7.5 s apart with the default generator (`60 s / 8`). Any latency model
below that spacing is invisible, so pass `--ticks-per-bar` when you care about
latency:

```sh
./build/xylovane_cli gen ticks /tmp/xv.dense 5000000 --ticks-per-bar 60000
```

```
ticks: 5000000 rows · 143.05 MiB · 5 chunks · 4 threads · 0.448 s · 11.17 M rows/s
```

With 60000 ticks per minute the spacing is 1 ms.

## 3. Run

The strategy defaults to the one that matches the dataset: `ema_cross` for bars,
`mean_reversion` for ticks. Choose the other one explicitly and the CLI refuses
instead of producing nonsense:

```sh
./build/xylovane_cli backtest /tmp/xv.dense
```
```
backtest: strategy ema_cross does not match a tick dataset (use --strategy mean_reversion)
```

Real run, with costs and latency:

```sh
./build/xylovane_cli backtest /tmp/xv.dense --order-latency-us 200 --jitter-us 3000 --taker-fee-bps 0.5
```

```
dataset   : /tmp/xv.dense (ticks, 5000000 events)
strategy  : mean_reversion
engine    : feed 20.0 us, order 200.0 us, jitter 3000.0 us
execution : slippage 0.00 bps, taker fee 0.50 bps, maker fee 0.00 bps
throughput: 34433995 events/s in 0.145 s
orders    : 35616 submitted, 13272 filled, 11210 rejected, 11134 cancelled
fills     : 24298 (11026 left a remainder)
latency   : p50 2000.0 us, p99 4000.0 us, p99.9 4000.0 us, max 4000.0 us (24298 samples)
equity    : 1000000.00 -> 803828.00 (-19.617 %)
ledger    : realized -135578.77, unrealized -18.76, fees 60574.47, position 375.180348
risk      : n/a (run spans 1.389 h, under a day; annualising would invent information)
drawdown  : 19.618 %
trades    : 14726 closing fills, win rate 22.38 %, profit factor 0.152
invariants: 0 violations
```

## Reading the report

- **throughput** is the wall-clock time of the run loop only — dataset mapping,
  generation and start-up are outside it.
- **orders** counts lifecycle outcomes: `cancelled` includes IOC orders that
  never crossed and remainders that could not fill.
- **fills / partial** — a fill that left part of an order unfilled counts as
  partial. On this synthetic feed the L1 depth is thin; ten thousand partial
  fills in twenty-four thousand is normal for it, not a bug.
- **latency** is engine-clock time from the decision to the execution. It is
  quantised by the data: with 1 ms ticks and 200 µs + up to 3 ms of jitter, a
  fill can only land on a tick, so p50 is 2 ms and p99 4 ms. With 60 s bars every
  fill waits for the next bar, so p50 is 60 s.
- **ledger** is the identity from the `BacktestResult` reference:
  `equity = initial + realized + unrealized - fees`. `unrealized` is printed as
  `position × (last_price − average_cost)`.
- **risk** prints `n/a` when the run spans less than a day; see the annualisation
  note in [the metrics reference](../reference/portfolio-and-metrics.md).
- **invariants** must be `0`. Anything else means a fill broke an engine rule
  (traded before its arrival time, non-positive size, through a limit) and the
  CLI exits `1`.

## Choosing the knobs

| Goal | Flag |
|---|---|
| Realistic queueing/network delay | `--order-latency-us`, `--feed-latency-us` |
| Latency tail (p99/p99.9) | `--jitter-us` larger than the tick spacing |
| Spread/impact cost | `--slippage-bps` |
| Exchange fees | `--taker-fee-bps`, `--maker-fee-bps` |
| Starting capital | `--cash` |
| Reproducible jitter | `--seed` |

Costs dominate on a zero-edge strategy. The same bar dataset with zero costs:

```sh
./build/xylovane_cli backtest /tmp/xv.bars1m --taker-fee-bps 0 --slippage-bps 0
```

```
equity    : 1000000.00 -> 1113861.10 (11.386 %)
ledger    : realized 114680.85, unrealized -819.75, fees 0.00, position 5465.000000
trades    : 26301 closing fills, win rate 30.70 %, profit factor 1.003
```

Profit factor 1.003 over 26k trades is what a strategy with no edge looks like:
the simulated P&L is the market's noise, not skill. Add 0.5 bps of fee and 1 bps
of slippage and the same run ends at 743 of 1,000,000:

```sh
./build/xylovane_cli backtest /tmp/xv.bars1m --taker-fee-bps 0.5 --slippage-bps 1 --order-latency-us 500
```
```
equity    : 1000000.00 -> 743.20 (-99.926 %)
ledger    : realized -677364.94, unrealized -0.51, fees 321891.35, position 3.000000
trades    : 26301 closing fills, win rate 27.99 %, profit factor 0.839
```

Turning over the whole account 26k times costs about three times the starting
capital in fees and slippage. The default strategies are demonstrations of the
interface, not candidates for trading.

## Troubleshooting

| Symptom | Cause |
|---|---|
| `strategy … does not match a tick dataset` | `--strategy` and dataset kind disagree |
| `invalid execution config` | `order_slots` not a power of two, negative latency, `max_resting_orders` outside `1…1024` |
| `arena exhausted while preparing the run` | Raise `ExecutionConfig::arena_bytes` (CLI uses the derived size) |
| Many `rejected` orders | Empty book side (tick mode requires top-of-book depth) or quantity zero |
| `p50` latency equals the bar interval | Expected: fills only happen at event boundaries |
| `invariants` non-zero, exit `1` | A real engine bug; the result is not usable |
