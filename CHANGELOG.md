# Changelog

All notable, user-facing changes are listed here. The project follows
[Semantic Versioning](https://semver.org/); the on-disk format has its own
version (`v1`) recorded in every dataset header.

## 0.1.0 — 2026-12-06

First commit. The framework is named **Xylovane**; nothing has been released
before this, so this entry describes the starting state rather than a diff.

### Added

- **Columnar dataset store** (`include/xylovane/`, `src/data_store.cpp`):
  128-byte header, 64-byte column descriptors, 64-byte-aligned columns, mapped
  read-only on open and validated before any column is exposed. Format version
  `1`, magic `XYLOVANE`, little-endian with an endian tag.
- **Atomic writer**: temp file in the destination directory, `msync`, `rename`.
  An interrupted write leaves the previous dataset intact.
- **CRC32C** (`src/crc32c.cpp`): ARMv8 CRC extension, x86 SSE4.2, and a
  software slicer fallback. Header, column table and per-column payload CRCs.
- **Synthetic market generator** (`src/synthetic.cpp`): GBM bars with an
  Ornstein–Uhlenbeck volatility process, and mean-reverting tick streams.
  Chunk-seeded, so output is independent of thread count.
- **CLI judge** (`xylovane_cli`): `gen`, `info`, `scan`, `bench`.
- **Swift interop library** (`xylovane_bridge`): narrow C++ surface for Swift 6
  C++ interop, blocking generation, pollable progress counters.
- **Verification suite**: 23 cases / 12,507 checks — layout arithmetic, CRC
  vectors, writer atomicity, open-time validation, mapping and column access,
  generator determinism, market invariants.
- **Documentation**: `README.md`, tutorial, how-to guides, reference pages for
  the CLI, C++ API, file format and bridge, plus architecture notes.

### Verified

- Linux x86_64, GCC 13, CMake 4.5.1, Release with LTO: build clean, all tests
  pass; also clean with `-Werror` and with ASan + UBSan.
- Benchmark on the same host (4 threads, synthetic data in page cache):
  2 M bars generated at 4.68 M rows/s, 20 M ticks at 12.52 M events/s; scans at
  roughly 5 GB/s.

### Known limitations

- No strategy, indicator, portfolio, matching or accounting code yet.
- No Apple Silicon build or measurement has been performed; the arm64 paths
  (Accelerate, NEON, ARM CRC32, `-mcpu=native`) are compile-guarded only.
- No Swift package, Xcode project or Metal renderer.
- No thread pool: generation creates threads per call.
- No licence file.
