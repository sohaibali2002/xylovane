# Architecture and design notes

This page explains why the current code looks the way it does, and where the
line between "implemented" and "planned" sits.

## Goal

A backtesting engine whose inner loop is limited by memory bandwidth and
instruction count rather than by allocation, parsing or abstraction layers,
targeting Apple Silicon and driven from a SwiftUI/Metal desktop app. Two
consequences shape everything here:

1. Market data is mapped, never parsed. A dataset is a file whose in-memory
   layout equals its on-disk layout, so opening is `mmap` plus validation.
2. Behaviour is deterministic. Same seed and same row count must produce
   identical bytes, regardless of thread count or scheduling.

## Storage: structure of arrays, fixed offsets

Each column is a contiguous run of one primitive type, so a sequential scan
touches the smallest possible number of cache lines and the compiler can
vectorise it without gather instructions. Fixed 64-byte alignment per column
means no record straddles a cache line at the start of a column, and offsets are
absolute, so a reader computes an address with one addition.

Two deliberate trade-offs:

- **Schema rigid at write time.** Adding a column means rewriting the dataset.
  That is fine for research data that is generated or imported once; it removes
  the indirection of a generic record layout.
- **Alignment is 64 bytes, not the CPU's cache line size.** On Apple Silicon
  `kCacheLine` is 128, while columns are aligned to 64
  (`kColumnAlign` in `binary_format.hpp`). 64 is the portable choice that keeps
  files identical across architectures; whether 128 helps on M-series chips is
  unmeasured here. Note that the comment above `XYLOVANE_CACHE_LINE` in
  `platform.hpp` claims storage uses the larger of the two — the code uses 64,
  so follow the constant, not the comment.

## Integrity

Cheap-to-compute CRC32C covers three levels: the 128-byte header (with its own
CRC field zeroed), the column table, and each column's bytes. Opening validates
the first two, so a corrupted schema is caught before a single row is read;
`verify_checksums()` covers the payload and is a deliberate, separate cost.
Hardware CRC is 8 bytes per instruction on ARMv8 and on x86 SSE4.2; elsewhere a
software slicer runs.

## Writes are atomic

The writer sizes a temp file in the destination directory, fills it through the
mapping, syncs, then renames over the target. There is no state in which a
reader sees a half-written dataset, and a crash costs at most a temp file. This
is why `create()` takes the final path rather than a "part" path: the atomicity
belongs to the store, not to the caller.

## Generation and determinism

Synthetic bars are geometric Brownian motion sampled with `substeps` intrabar
steps, with an Ornstein–Uhlenbeck process driving volatility; ticks are
mean-reverting arrivals. Both are split into chunks of `rows_per_chunk`
(default 1 Mi rows), and each chunk's RNG is seeded from `(seed, chunk index)`.
Chunk boundaries are therefore invisible in the output: one thread and eight
threads produce the same bytes, which is what the test suite asserts by
comparing CRCs. The RNG is `xoshiro256**` seeded through `splitmix64` — fast
enough that generation is bandwidth-bound, and allocation-free.

`-ffast-math` is applied to `src/synthetic.cpp` alone, and is dropped when
sanitizers are on. Nothing that touches accounting or integrity is compiled
with it.

## Threading, today and later

Generation currently spawns `std::thread` workers for the duration of one call
and joins them. That is simple and correct, but it pays thread-creation cost on
every run and cannot be reused by the strategy layer. A persistent pool is
planned; until then, `threads = 0` means "one per hardware thread" and the
`chunks` field in `GenReport` tells you how the work was split.

## The Swift boundary

The bridge exists because Swift 6 C++ interop is easiest to trust with a narrow
surface: plain structs, primitives, `noexcept` functions and a `Status` enum —
no templates, no `std::string`, no `std::span`, no exceptions. It also gives the
UI a progress channel that is safe to poll from another thread (relaxed atomic
counters).

## Status by phase

| Phase | Content | State |
|---|---|---|
| 1 | Binary columnar store, layout, CRC32C, atomic writer | Implemented, tested |
| 2 | Synthetic bar/tick generation, CLI judge, Swift bridge | Implemented, tested |
| 3 | Indicator and portfolio kernels over the mapped columns | Not started |
| 4 | Event loop, order book, execution simulation, latency measurement | Not started |
| 5 | Persistent thread pool, scheduling | Not started |
| 6 | SwiftUI/Metal front end and a Swift package | Not started |

Stated plainly: Xylovane today is a fast, verified data layer with a generator
and an interop shim. It is not yet a backtester, and no part of the repository
should be read as claiming otherwise.

## What would change this design

- Datasets larger than RAM: the mapping already handles it (the OS pages from
  disk), but scans would become I/O-bound and want explicit `advise` hints and
  column pruning.
- Variable-length or nested data (order books with depth): SoA of primitives
  stops fitting, and an index-plus-blob layout would be needed.
- Cross-machine datasets: the endian tag already rejects the wrong byte order;
  a portable 128 vs 64 alignment story would matter before exchanging files
  between architectures.
