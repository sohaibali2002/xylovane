# Quickstart: first dataset in five minutes

This tutorial takes you from a clean checkout to a verified dataset file you can
inspect. It assumes a shell, CMake and a C++23 compiler.

## 1. Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

You should see the configure summary and a successful link:

```
-- xylovane: build type Release, C++23, Apple Silicon=FALSE
-- xylovane: platform flags -march=native
```

`Apple Silicon=FALSE` is expected on Linux and on Intel macOS; on an arm64 Mac
it reports `TRUE` and adds Accelerate to the link line.

## 2. Confirm the build is sane

```sh
ctest --test-dir build --output-on-failure
```

```
    Start 1: xylovane_tests
1/1 Test #1: xylovane_tests ...................   Passed    0.08 sec

100% tests passed out of 1
```

## 3. Generate a dataset

One million one-minute bars, four worker threads, fixed seed:

```sh
./build/xylovane_cli gen bars /tmp/bars.xylovane 1000000 --threads 4 --seed 7
```

```
bars: 1000000 rows · 45.78 MiB · 1 chunks · 4 threads · 0.291 s · 3.44 M rows/s
```

The file appeared atomically: while it is being written it exists only as
`/tmp/bars.xylovane.tmp.<pid>.<n>` in the same directory.

## 4. Inspect it

```sh
./build/xylovane_cli info /tmp/bars.xylovane
```

```
path      : /tmp/bars.xylovane
format    : v1 · 6 columns · 1000000 rows
mapped    : 45.78 MiB
  [0] ts_ns    i64  timestamp  offset=512 stride=8 crc=yes
  [1] open     f64  price      offset=8000512 stride=8 crc=yes
  [2] high     f64  price      offset=16000512 stride=8 crc=yes
  [3] low      f64  price      offset=24000512 stride=8 crc=yes
  [4] close    f64  price      offset=32000512 stride=8 crc=yes
  [5] volume   f64  volume     offset=40000512 stride=8 crc=yes
checksums : verified
```

Two things worth noticing:

- Opening a dataset maps the file and validates it; it does not read the rows
  into memory. `mapped` is the file size.
- The header and column table take the first 512 bytes, then each column is
  8,000,000 bytes (`1000000 rows × 8 bytes`) laid back to back, so the file is
  `512 + 6 × 8,000,000 = 48,000,512` bytes, i.e. 45.78 MiB.

## 5. Re-check the checksums by streaming

```sh
./build/xylovane_cli scan /tmp/bars.xylovane --verify
```

```
checksum  : crc32c 0xb643ea7c
rows      : 1000000
scan      : 45.78 MiB in 0.009 s · 5.60 GB/s · 116.66 M rows/s
latency   : 0.8 ns/row · block p50 0.05 ms · p99 0.05 ms · p99.9 0.05 ms
price     : first 100.0000 · last 107.7200 · min 65.9700 · max 146.1400 · mean 97.7960
integrity : all column checksums verified
map       : 0.001 ms
```

The `crc32c` value is the header checksum. `scan` recomputes every column CRC
over the mapping and fails loudly if one disagrees.

## 6. Reproduce it

Generation is deterministic per seed: rerunning step 3 with the same seed and
row count produces the same bytes and therefore the same checksum.

```sh
./build/xylovane_cli gen bars /tmp/bars2.xylovane 1000000 --threads 1 --seed 7
./build/xylovane_cli info /tmp/bars2.xylovane | head -1
```

Number of threads does not change the result: each chunk is seeded from
`(seed, chunk index)`, so `--threads 1` and `--threads 4` agree byte for byte.

## Where to go next

- Options and output fields: [CLI reference](../reference/cli.md).
- What the bytes mean: [file format](../reference/file-format.md).
- Using this from Swift: [use from Swift](../how-to/use-from-swift.md).
