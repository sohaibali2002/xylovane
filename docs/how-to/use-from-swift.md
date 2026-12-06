# How to use Xylovane from a SwiftUI app

Xylovane ships one artefact for Swift: the `xylovane_bridge` shared library and
its module map. This guide walks through wiring it into an Xcode target.

**Not verified:** there is no Swift toolchain and no Xcode on the machine this
repository was developed on, so the Swift snippet below has never been
compiled. It is written against the header's actual C++ declarations
([bridge reference](../reference/bridge-c-api.md)); treat the exact Swift
spellings as needing confirmation on your machine.

## 1. Build the library

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DXYLOVANE_BUILD_BRIDGE=ON
cmake --build build -j
```

On macOS/arm64 this produces `build/libxylovane_bridge.dylib`.

## 2. Add it to the Xcode target

1. Drag `libxylovane_bridge.dylib` into the app target's *Frameworks,
   Libraries, and Embedded Content*, set to *Embed & Sign*.
2. In *Build Settings → Header Search Paths*, add the repository's `include/`
   directory (or the installed prefix's `include/`).
3. Set *C++ and Objective-C Interoperability* to `C++ / Objective-C++`.
4. Set the C++ language standard to C++23.

The module map at `include/module.modulemap` declares
`module CXylovaneBridge { header "xylovane_bridge/XylovaneBridge.h"; … }`, which
is what makes `import CXylovaneBridge` work. It sits at the root of `include/`
because that is where both SwiftPM and Xcode look for it.

Swift code that wants a dataset without touching the C++ boundary should use the
`XylovaneKit` target of the package instead: `XylovaneDataset`,
`StrategyProgram`, `run`, `validate` and `runSweep` are documented in
[apple-silicon-app.md](apple-silicon-app.md). The declarations below remain the
underlying surface.

The 0.3.0 module name was `XylovaneBridge`; it was renamed to `CXylovaneBridge`
in 0.4.0 so the module, the SwiftPM target and the xcframework all share one
name. Declarations are still reached through the `xylovane_bridge` namespace.
Code written against 0.3.0 keeps compiling: `include/xylovane_bridge/` still
carries a module map for the old `import XylovaneBridge` spelling when that
directory is on the header search path. Both spellings are checked from the
command line with `swiftc -typecheck -cxx-interoperability-mode=default`.

## 3. Open a dataset

```swift
import CXylovaneBridge

var handle = DatasetHandle(impl: nil)
let status = open_dataset("/tmp/bars.xylovane", &handle)
guard status == .ok else {
    let detail = String(cString: last_error_message())
    fatalError("open failed: \(detail)")
}
defer { close_dataset(&handle) }

let rows = dataset_row_count(&handle)
let close = dataset_column_named(&handle, "close")
if let data = close.data {
    // `close.count` f64 values, `close.stride_bytes` bytes apart.
    let prices = UnsafeBufferPointer(
        start: data.assumingMemoryBound(to: Double.self),
        count: Int(close.count))
    print("\(rows) rows, first close \(prices[0])")
}
```

Rules the bridge guarantees, which the Swift side can rely on:

- No exceptions cross the boundary; every failure is a `Status` plus
  `last_error_message()` (thread-local).
- `ColumnView.data` points into the mapped file and stays valid until
  `close_dataset`. Copy it if you need it after that.
- A missing column or role returns a `ColumnView` with `data == nil` and
  `index == -1`.
- `dataset_verify_checksums` streams every column; it is the only call that
  proves the payload is intact (opening validates metadata only).

## 4. Generate data from the app

```swift
var params = default_bar_gen_params()
params.threads = 0          // one worker per hardware thread
params.seed = 7
if generate_bars("/tmp/new.xylovane", 1_000_000, &params) != .ok {
    print(String(cString: last_error_message()))
}
```

Generation blocks. Run it on a background task, and poll
`progress_fraction()` / `progress_state()` from the UI while it runs
(`0` idle, `1` running, `2` done, `3` failed).

## 5. Draw it with Metal

The store hands Metal a pointer, not an array: `ColumnView.data` is the mapped
bytes of one column. Upload with `MTLBuffer(bytesNoCopy:length:options:deallocator:)`
using `count * stride_bytes` and `.storageModeShared` on unified memory, and the
GPU reads the same pages the CPU read — no copy. Dispose the buffer before
calling `close_dataset`.

The app ships this path in `app/XylovaneApp/Sources/Metal/EquityChart.swift`:
it copies a run's curve to `Float` once (iOS Metal has no 64-bit floats), then a
compute kernel reduces the visible window to one min/max pair per screen column
per frame.

**Not verified:** neither the upload path nor the renderer has been compiled or
run — that needs macOS and Xcode, which the checks here do not have.

## If something fails

| Symptom | Likely cause |
|---|---|
| `import CXylovaneBridge` not found | `include/` missing from Header Search Paths, or interop not enabled |
| Undefined symbols at link time | dylib not added to the target, or an arm64/x86_64 mismatch with the app |
| `open_dataset` returns `corrupt` | File truncated by a killed write — regenerate it; completed writes are atomic |
| `open_dataset` returns `unsupported` | Dataset written by a newer format version |
