# `xylovane_cli` reference

The CLI judge exercises the data layer from a shell. It is built when
`XYLOVANE_BUILD_BENCHMARKS=ON` (the default) and lands at `build/xylovane_cli`.

## Synopsis

Running it with no arguments prints usage to stderr and exits `2`:

```
xylovane_cli - storage and generation judge
  gen bars  <path> <rows> [--threads N] [--seed N]
  gen ticks <path> <rows> [--threads N] [--seed N]
  info <path>
  scan <path> [--verify]
  bench [--bars N] [--ticks N] [--dir PATH] [--threads N]
```

## Exit codes

| Code | Meaning |
|---|---|
| `0` | Command completed; for `scan --verify`, every checksum matched |
| `1` | The operation failed: file missing, mapping refused, corrupt dataset, generation error |
| `2` | Usage error: unknown command, missing argument, `rows` not a positive integer |

Failures print a `… failed: <status> (<detail>)` line to stderr, for example:

```
info failed: cannot open file (open failed: No such file or directory)
```

## `gen`

```
xylovane_cli gen <bars|ticks> <path> <rows> [--threads N] [--seed N]
```

Writes a new dataset atomically. `rows` must be greater than zero. If the path
already exists it is replaced on success; on failure the old file is left
untouched and the temp file is removed.

| Option | Default | Meaning |
|---|---|---|
| `--threads N` | `0` | Worker threads; `0` means "one per hardware thread" |
| `--seed N` | per-kind default | Seed for the generator; `0` is a valid explicit seed |

Defaults when `--seed` is omitted: `bars` uses `0x9E3779B97F4A7C15`, `ticks`
uses `0x51ED270B3A9C0FF1`. Options are read as `name value` pairs after `rows`;
unrecognised flags are ignored, a flag with no value is ignored.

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
