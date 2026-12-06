# How to build, configure and verify Xylovane

## Build the default configuration

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

`Release` is the default if you pass no build type, so
`cmake -S . -B build` gives the same result. Use `--fresh` on an existing build
directory after changing toolchains or moving the source tree:

```sh
cmake -S . -B build --fresh
```

## Options

All options are CMake cache variables; set them with `-D<name>=ON|OFF`.

| Option | Default | Effect |
|---|---|---|
| `XYLOVANE_BUILD_TESTS` | `ON` | Build `xylovane_tests` and register it with CTest |
| `XYLOVANE_BUILD_BENCHMARKS` | `ON` | Build the `xylovane_cli` judge |
| `XYLOVANE_BUILD_BRIDGE` | `ON` | Build the `xylovane_bridge` shared library |
| `XYLOVANE_ENABLE_LTO` | `ON` | Enable interprocedural optimisation when the toolchain supports it |
| `XYLOVANE_NATIVE_ARCH` | `ON` | Tune for the build host (`-mcpu=native` on arm64 macOS, `-march=native` elsewhere) |
| `XYLOVANE_WARNINGS_AS_ERRORS` | `OFF` | Add `-Werror` |
| `XYLOVANE_ENABLE_SANITIZERS` | `OFF` | AddressSanitizer + UndefinedBehaviorSanitizer, and disables `-ffast-math` |

`XYLOVANE_NATIVE_ARCH=OFF` is what you want when the binary must run on a
different machine than it was built on.

## Verify a change

```sh
ctest --test-dir build --output-on-failure
```

The suite prints one `PASS` line per case; a clean run ends with

```
35276 checks · 0 failed cases · 0 failed checks
```

Two stricter configurations are worth running before pushing a change that
touches the store, the generator, the engine or the portfolio:

```sh
cmake -S . -B build-werror -DCMAKE_BUILD_TYPE=Release -DXYLOVANE_WARNINGS_AS_ERRORS=ON
cmake --build build-werror -j && ./build-werror/xylovane_tests

cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DXYLOVANE_ENABLE_SANITIZERS=ON
cmake --build build-asan -j && ./build-asan/xylovane_tests
```

Both were run on Linux x86_64 (GCC 13): compile clean with `-Werror`, and
35,276 checks pass under ASan + UBSan. Keep the sanitizer build in
`RelWithDebInfo`; the sanitizers need line information to be useful.

## Run one test case

`xylovane_tests` takes no arguments: it runs every case. To narrow output
without changing the binary, filter the printed lines:

```sh
./build/xylovane_tests | grep -v '^PASS'
```

## Install

```sh
cmake --install build --prefix /path/to/prefix
```

That installs `libxylovane.a`, `libxylovane_bridge.<ext>`, and the two header
trees `include/xylovane/` and `include/xylovane_bridge/` (with its
`module.modulemap`). There is no `xylovane-config.cmake` yet, so downstream
CMake projects must link the archive by path.

## macOS notes

On arm64 macOS the build additionally:

- locates `Accelerate.framework` and links it into `xylovane`;
- passes `-mcpu=native` (falling back to `-mcpu=apple-m1` when the flag is
  unavailable, for older toolchains and cross builds);
- sets `INSTALL_RPATH` to `@loader_path` on the bridge so a SwiftUI app bundle
  can embed the dylib next to its executable.

**Not verified:** none of the Apple-specific configuration has been built here;
this repository was developed on Linux x86_64. `include/xylovane/platform.hpp`
guards every architecture-specific path, and the Linux build exercises only the
portable branches.

## Troubleshooting

`-march=native` is unsupported: the configure step tests the flag and silently
drops it, so no action is needed — check the `xylovane: platform flags` line.

`ctest` reports "No tests were found": the build was configured with
`XYLOVANE_BUILD_TESTS=OFF`, or you are pointing `--test-dir` at a directory that
was never configured.

Sanitizer build fails to link: `XYLOVANE_ENABLE_SANITIZERS` adds the sanitizer
runtime to both compile and link flags; mixing it with a prebuilt
`libxylovane.a` from a non-sanitizer directory produces undefined symbols. Use a
separate build directory, as above.
