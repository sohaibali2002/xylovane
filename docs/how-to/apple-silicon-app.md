# Build and run the Apple Silicon app

How to build the Swift package on a Mac, run the multiplatform app, and read
what the app does and does not prove. Everything below concerns the Swift side;
the engine itself is built and tested with CMake as described in
[build-and-test.md](build-and-test.md).

## What you need

| Piece | Version | Why |
|---|---|---|
| macOS | 14 (Sonoma) or later | `Package.swift` platform floor |
| Xcode | 16 or later | Swift 6 plus C++ interoperability |
| Swift | 6.0 | the package tools version |
| XcodeGen | 2.42 (optional) | regenerates `app/XylovaneApp`'s project |

iOS 17 is the floor for the same app; everything in `Sources` is shared, and the
only platform conditionals are `NSViewRepresentable` versus `UIViewRepresentable`
around `MTKView`.

## Build the package

```bash
# libraries only: the bridge and the Swift wrapper
swift build

# the Swift wrapper's tests (they run the real engine through the C++ boundary)
swift test

# the app as a SwiftPM executable (macOS; no app bundle, so no Info.plist)
swift run XylovaneApp
```

`swift build` compiles `src/` and `bridge/` as the `CXylovaneBridge` target with
`-std=c++23`, then builds `XylovaneKit` against it. `XylovaneApp` is added to the
manifest only when the host is macOS, so a Linux `swift build` never pretends to
build it.

### Why the package is local-only

`Package.swift` passes `-std=c++23` as an unsafe flag because SwiftPM's
`cxxLanguageStandard` stops at C++20. SwiftPM refuses unsafe flags in remote
dependencies, so depend on this package by path (as the app project does) or use
the xcframework below.

## Build the xcframework

```bash
scripts/build_xcframework.sh              # writes dist/XylovaneBridge.xcframework
scripts/build_xcframework.sh --no-clean   # reuse the CMake build trees
```

The script configures CMake twice (macos-arm64, ios-arm64), builds the
`xylovane_bridge` target, copies the headers and module map, and folds both
slices with `xcodebuild -create-xcframework`. It refuses to run on anything but
macOS with Xcode installed.

## Generate and open the Xcode project

```bash
cd app/XylovaneApp
xcodegen generate
open XylovaneApp.xcodeproj
```

The project depends on the package at `../..`, so the engine compiles once
through SwiftPM rather than linking a stale framework. To ship the prebuilt
slices instead, run the script and replace the package dependency with the
framework in `project.yml`.

## What the app screens do

| Screen | Job | Engine calls |
|---|---|---|
| Data | generate synthetic bars on device, or open a `.xylovane` file | `generate_bars`, `open_dataset`, `dataset_column_by_role` |
| Build | stack up to four conditions, drag parameters | `ast_program_valid`, `ast_run` (debounced 250 ms) |
| Results | equity band, Sharpe, deflated Sharpe, drawdown, fills | `backtest_equity_curve`, `backtest_validate` |
| Sweep | grid progress, parameter heatmap, stability and DSR | `sweep_start` … `sweep_entry_at`, `sweep_best_equity_curve` |

The chart reads the same `UnsafeBufferPointer<Double>` the bridge hands out; a
compute kernel turns the visible window into one min/max pair per screen column
each frame, and the draw call is two vertices per column. That is what holds
120 Hz on a ProMotion display over a multi-million point curve.

## What this does not prove

- The app sources have not been compiled in Xcode by this repository's checks.
  On Linux, `swiftc -parse` only checks syntax: it cannot see SwiftUI, Metal or
  UIKit at all. Build it in Xcode and treat the first build as the real test.
- The Metal shaders are compiled at runtime with `makeLibrary(source:)`; a
  shader error surfaces as a failed renderer at launch, not at build time.
- `build_xcframework.sh` has not been run end to end, because it needs macOS.
- No Apple Silicon benchmark exists. The Linux numbers in the README say what the
  engine does on x86_64; they are not an Apple Silicon result.

## Measuring on a Mac

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/benchmarks/xylovane_cli gen bars /tmp/bars.xylovane 2000000 --threads 0
./build/benchmarks/xylovane_cli sweep /tmp/bars.xylovane \
  --fast 4:40:4 --slow 20:200:10 --compare-cache
```

`--compare-cache` runs the same grid twice and prints both wall times plus a
bit-identity check; `powermetrics` or Instruments' CPU counters around that
command are what turn it into an Apple Silicon claim.
