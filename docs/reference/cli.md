# `xylovane_cli` reference

The CLI judge exercises the data layer and the execution engine from a shell.
It is built when `XYLOVANE_BUILD_BENCHMARKS=ON` (the default) and lands at
`build/xylovane_cli`.

## Synopsis

Running it with no arguments prints usage to stderr and exits `2`:

```
xylovane_cli - storage, generation and execution judge
  gen bars  <path> <rows> [--threads N] [--seed N]
  gen ticks <path> <rows> [--threads N] [--seed N]
            [--ticks-per-bar N] [--bar-seconds F]
  info <path>
  scan <path> [--verify]
  bench [--bars N] [--ticks N] [--dir PATH] [--threads N]
  backtest <path> [--strategy ema_cross|mean_reversion]
                  [--feed-latency-us N] [--order-latency-us N]
                  [--jitter-us N] [--slippage-bps F]
                  [--taker-fee-bps F] [--maker-fee-bps F]
                  [--cash F] [--seed N]
  sweep <path> [--fast A:B:S] [--slow A:B:S] [--alloc F]
               [--threads N] [--long-only] [--trials N]
               [--mc-paths N] [--top N] [--cash F]
               [--slippage-bps F] [--taker-fee-bps F] [--seed N]
  walk-forward <path> --train ROWS [--holdout ROWS] [--step ROWS]
               [--fast A:B:S] [--slow A:B:S] [--threads N] [--long-only]
               [--slippage-bps F] [--taker-fee-bps F]
```

## Exit codes

| Code | Meaning |
|---|---|
| `0` | Command completed; for `scan --verify`, every checksum matched |
| `1` | The operation failed: file missing, mapping refused, corrupt dataset, generation error |
| `2` | Usage error: unknown command, missing argument, `rows` not a positive integer |

`backtest` exits `1` when a run fails or reports invariant violations, `2` on a
usage error (unknown flag, unknown strategy, negative latency).

Failures print a `… failed: <status> (<detail>)` line to stderr, for example:

```
info failed: cannot open file (open failed: No such file or directory)
```

## `gen`

```
xylovane_cli gen <bars|ticks> <path> <rows> [options]
```

Writes a new dataset atomically. `rows` must be greater than zero. If the path
already exists it is replaced on success; on failure the old file is left
untouched and the temp file is removed.

| Option | Default | Meaning |
|---|---|---|
| `--threads N` | `0` | Worker threads; `0` means "one per hardware thread" |
| `--seed N` | per-kind default | Seed for the generator; `0` is a valid explicit seed |
| `--ticks-per-bar N` | `8` | Ticks per synthetic bar (ticks only); spacing is `bar interval / N` |
| `--bar-seconds F` | `60` | Bar interval (ticks only); 60 s with 8 ticks gives 7.5 s spacing |

Defaults when `--seed` is omitted: `bars` uses `0x9E3779B97F4A7C15`, `ticks`
uses `0x51ED270B3A9C0FF1`. Options are read as `name value` pairs after `rows`;
unrecognised flags are ignored, a flag with no value is ignored.

Quote ticks carry `quote_size_multiplier` (10) times a single print's size, so
one trade does not empty the visible level; a feed with one-print depth would
reject nearly every taker order.

On success it prints one line:

```
bars: 1000000 rows · 45.78 MiB · 1 chunks · 4 threads · 0.291 s · 3.44 M rows/s
```

`chunks` is the number of contiguous row blocks the run was split into — one
per (thread, slice) unit of work, so a small run reports `1 chunks` regardless
of thread count.

## `info`

```
xylovane_cli info <path>
```

Maps the dataset, validates it, prints the summary and per-column table, then
unmaps. It does not stream column data; use `scan` for that.

```
path      : /tmp/bars.xylovane
format    : v1 · 6 columns · 1000000 rows
mapped    : 45.78 MiB
  [0] ts_ns    i64  timestamp  offset=512 stride=8 crc=yes
  ...
checksums : verified
```

`checksums : verified` means the header CRC and the column-table CRC matched on
open. It does not imply the column data was verified — that is what
`scan --verify` does.

## `scan`

```
xylovane_cli scan <path> [--verify]
```

Streams every byte of every column and reports:

```
checksum  : crc32c 0xb643ea7c
rows      : 1000000
scan      : 45.78 MiB in 0.009 s · 5.25 GB/s · 109.31 M rows/s
latency   : 0.8 ns/row · block p50 0.05 ms · p99 0.05 ms · p99.9 0.05 ms
price     : first 100.0000 · last 107.7200 · min 65.9700 · max 146.1400 · mean 97.7960
map       : 0.001 ms
```

| Line | Meaning |
|---|---|
| `checksum` | CRC32C chained over every byte of every column, in column order |
| `scan` | Wall time and bandwidth of that pass |
| `latency` | Nanoseconds per row, plus a latency histogram of blocks within the pass |
| `price` | Statistics of the first `price`-role column; omitted when the dataset has none |
| `map` | Time to map and validate the file |

With `--verify`, one more line appears and a mismatch changes the exit code:

```
integrity : all column checksums verified
```

## `bench`

```
xylovane_cli bench [--bars N] [--ticks N] [--dir PATH] [--threads N]
```

Generates a bars dataset and a ticks dataset, then scans each one. Defaults:
`--bars 2000000`, `--ticks 20000000`, `--threads 0`, `--dir /tmp`. Files are
written as `<dir>/xylovane-bench-bars.xylovane` and
`<dir>/xylovane-bench-ticks.xylovane` and are left in place. Output:

```
arch      : x86_64 · portable fallback
cache line: 64 bytes

bars  : 2000000 bars in 0.427 s → 4.68 M bars/s · 91.55 MiB · 4 threads
ticks : 20000000 events in 1.598 s → 12.52 M events/s · 572.21 MiB · 4 threads
```

followed by the `scan` block for each file.

`arch` reports `apple-silicon` when the build targeted arm64 macOS and
`portable fallback` otherwise. `cache line` is the value of
`xylovane::kCacheLine` for the build.

## `backtest`

```
xylovane_cli backtest <path> [--strategy ema_cross|mean_reversion]
                       [--feed-latency-us N] [--order-latency-us N]
                       [--jitter-us N] [--slippage-bps F]
                       [--taker-fee-bps F] [--maker-fee-bps F]
                       [--cash F] [--seed N]
  sweep <path> [--fast A:B:S] [--slow A:B:S] [--alloc F]
               [--threads N] [--long-only] [--trials N]
               [--mc-paths N] [--top N] [--cash F]
               [--slippage-bps F] [--taker-fee-bps F] [--seed N]
  walk-forward <path> --train ROWS [--holdout ROWS] [--step ROWS]
               [--fast A:B:S] [--slow A:B:S] [--threads N] [--long-only]
               [--slippage-bps F] [--taker-fee-bps F]
```

Maps a dataset, picks the run mode from its schema (a close column means bars,
otherwise ticks), runs the matching reference strategy through the execution
engine and prints one report. `--strategy` defaults to `auto`, which is the
strategy that matches the dataset; naming the other one is refused with exit `2`
rather than silently producing a meaningless run.

| Option | Default | Meaning |
|---|---|---|
| `--strategy` | `auto` | `ema_cross` (bars) or `mean_reversion` (ticks) |
| `--feed-latency-us` | `20` | Feed delay added to the engine clock |
| `--order-latency-us` | `50` | Decision-to-live delay per order |
| `--jitter-us` | `0` | Uniform per-order jitter `[0, jitter]`, seeded |
| `--slippage-bps` | `0` | Adverse move on taker fills |
| `--taker-fee-bps` | `0` | Fee on aggressive fills |
| `--maker-fee-bps` | `0` | Fee on fills of resting orders |
| `--cash` | `1000000` | Starting cash |
| `--seed` | engine default | Seed for latency jitter |

Output, from a 5,000,000-tick dataset with 1 ms spacing:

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

`risk` prints `n/a` when the run spans less than a day. What each line means, and
how to choose the knobs, is in
[how-to/backtest.md](../how-to/backtest.md); the definitions are in the
[portfolio reference](portfolio-and-metrics.md).

## `sweep`

Runs every EMA fast/slow pair on the grid through the AST strategy, prints the
best pair with its metrics and stability, validates it (deflated Sharpe against
the grid size, block bootstrap of drawdown), and lists the top `--top` cells.
Grid axes are `first:last:step`; defaults are `4:20:4` and `24:60:6`.

```
$ ./build/xylovane_cli sweep /tmp/bars.xylovane --fast 4:20:4 --slow 24:60:6 --mc-paths 300
sweep: 35 combinations on 16 threads ...
dataset    : /tmp/bars.xylovane (bars, 200000 events)
grid       : fast 4..20 step 4 x slow 24..60 step 6 = 35
runtime    : 35 backtested in 0.05 s (689.2 runs/s)
invariants : 0 violations

best       : fast 12 slow 24
  equity   : 1000000.00 -> 977547.58 (-2.245 %)
  risk     : sharpe -0.017, sortino -0.024, max drawdown 23.723 %
  trades   : 7508 fills, win rate 32.61 %, profit factor 0.994
  stability: 1.00 (neighbour support; heuristic, not a probability)
  deflated : sharpe -0.000 per sample, DSR 0.016 against 35 trials (expected max 0.005)
  bootstrap: max drawdown p50 21.42 %, p95 37.70 %, p99 45.45 % (300 paths)
             terminal return p05 -30.64 %, p50 -1.86 %, p95 40.08 %
```

`--trials` defaults to the number of combinations actually run; that number is
what the deflated Sharpe deflates by. A `DSR` near zero is the expected result
for a demo strategy with no edge, and it is printed next to the Sharpe so the
best-of-grid figure cannot be read as one. Exit code `130` means the sweep was
cancelled before finishing.

### Indicator cache switches (0.4.0)

| Flag | Effect |
|---|---|
| `--indicator-cache` | build one shared cache of the grid's distinct EMA columns before running, instead of computing them per combination |
| `--compare-cache` | run the same grid twice (cached, then per-combination), print both wall times, the speedup and whether the results are bit-identical; exits `3` if they differ |

Both are off by default because the cache was measured, not assumed: on 200,000
bars and 696 combinations it was **2-3 % slower** than recomputing, and the
results were bit-identical. `--compare-cache` exists so that claim can be
re-checked on other hardware (Apple Silicon in particular) instead of taken on
trust. The report line is either

```
indicators : 53 shared columns (80.9 MB, built in 0.048 s)
indicators : computed per combination (no shared cache)
```

## `walk-forward`

Optimises the grid on each in-sample window and trades the next holdout window
with the winning pair. `--train` is required; `--step` defaults to `--train`,
`--holdout` to `--step`.

```
$ ./build/xylovane_cli walk-forward /tmp/bars.xylovane --train 40000 --holdout 20000 \
      --fast 4:12:4 --slow 24:48:8
windows    : 4, 52 backtests in 0.11 s

  train                test                 fast slow  in-sharpe  oos-return %  oos-dd %
  [     0,  40000)  [ 40000,  60000)     4   40      0.991       -5.532     5.946
  [ 40000,  80000)  [ 80000, 100000)     4   24     -2.162       +4.150     6.074
  [ 80000, 120000)  [120000, 140000)     4   32      3.640       -8.169     9.141
  [120000, 160000)  [160000, 180000)    12   24     -2.902       +1.257     5.646

out-of-sample: compounded -8.513 %, mean sharpe -1.694, 2/4 profitable windows
note         : this is one path through one synthetic market model; it is not evidence of an edge
```

The compounded out-of-sample figure is the only forward-looking number in the
report, and it is one path through a synthetic model: negative is a normal
result, and positive is not evidence of an edge. `in-sharpe` is the selection-
biased figure the optimiser saw; it is printed to be compared with, not trusted.
