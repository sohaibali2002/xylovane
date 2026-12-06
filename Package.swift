// swift-tools-version: 6.0
//
// Xylovane for Swift 6: the C++ engine as a package target, a zero-copy
// Swift wrapper, and the multiplatform SwiftUI/Metal app.
//
// Three facts this manifest encodes on purpose:
//
//   * CXylovaneBridge compiles the engine's own sources rather than linking a
//     prebuilt blob, so `swift build` type-checks the exact C++ the tests
//     cover. scripts/build_xcframework.sh produces the binary artefact for
//     distribution; app/XylovaneApp's XcodeGen project consumes that one.
//   * XylovaneKit is plain Swift over the C++ boundary and builds everywhere
//     the toolchain runs, including Linux, which is where its tests are run.
//   * XylovaneApp (SwiftUI + Metal) is Apple-only and is added to the package
//     only on macOS, so a Linux `swift build` never pretends to build it.
//
// `-std=c++23` is passed as an unsafe flag: SwiftPM's cxxLanguageStandard stops
// at C++20, and the engine is written against C++23. Unsafe flags make this
// package unusable as a remote dependency; it is meant to be used as a local
// package (or through the xcframework), which is stated in the README.

import PackageDescription

let applePlatforms: [Platform] = [.macOS, .iOS]

let bridgeTarget = Target.target(
    name: "CXylovaneBridge",
    path: ".",
    sources: ["src", "bridge"],
    publicHeadersPath: "include",
    cxxSettings: [
        .unsafeFlags(["-std=c++23"]),
        // CMake passes the same definition; SwiftPM has to be told, otherwise
        // bridge_version() reports the "dev" fallback instead of a release.
        .define("XYLOVANE_PROJECT_VERSION", to: "\"0.4.0\""),
    ],
    linkerSettings: [
        .linkedFramework("Accelerate", .when(platforms: applePlatforms)),
    ]
)

let kitTarget = Target.target(
    name: "XylovaneKit",
    dependencies: ["CXylovaneBridge"],
    path: "Sources/XylovaneKit",
    swiftSettings: [.interoperabilityMode(.Cxx)]
)

let kitTests = Target.testTarget(
    name: "XylovaneKitTests",
    dependencies: ["XylovaneKit"],
    path: "Tests/XylovaneKitTests",
    swiftSettings: [.interoperabilityMode(.Cxx)]
)

#if os(macOS)
let appTargets: [Target] = [
    .executableTarget(
        name: "XylovaneApp",
        dependencies: ["XylovaneKit"],
        path: "app/XylovaneApp",
        // XcodeGen's spec and the app's Info.plist belong to the Xcode project,
        // not to the SwiftPM executable target.
        exclude: ["project.yml", "Sources/Info.plist"],
        swiftSettings: [.interoperabilityMode(.Cxx)]
    )
]
let appProducts: [Product] = [
    .executable(name: "XylovaneApp", targets: ["XylovaneApp"])
]
#else
// SwiftUI and Metal do not exist here; the app sources are still in the
// repository and are built by Xcode on Apple platforms.
let appTargets: [Target] = []
let appProducts: [Product] = []
#endif

let package = Package(
    name: "Xylovane",
    platforms: [.macOS(.v14), .iOS(.v17)],
    products: [
        .library(name: "XylovaneKit", targets: ["XylovaneKit"]),
        .library(name: "CXylovaneBridge", targets: ["CXylovaneBridge"]),
    ] + appProducts,
    targets: [bridgeTarget, kitTarget, kitTests] + appTargets,
    // The clang importer that builds the C++ module for Swift reads this, not
    // the per-target cxxSettings: without it the bridge header is parsed as
    // pre-C++17 and <span>/<string_view> look missing.
    cxxLanguageStandard: .cxx20
)
