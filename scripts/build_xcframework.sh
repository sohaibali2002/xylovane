#!/usr/bin/env bash
#
# Build XylovaneBridge.xcframework from the engine's own sources.
#
# Produces a static library for each Apple platform (macOS arm64 and iOS arm64)
# with the bridge headers and module map attached, then folds them into one
# XCFramework with xcodebuild. The SwiftUI app project consumes the result, so
# app builds do not recompile the C++ on every clean.
#
# Requirements, none of them optional: macOS, Xcode command line tools, CMake
# 3.24+, and an Apple Silicon Mac for native tuning. This script cannot run on
# Linux or on an Intel Mac targeting arm64 iOS without a cross toolchain; it
# exits with a message rather than producing something mislabelled.
#
# Usage:
#   scripts/build_xcframework.sh [--output-dir dist] [--no-clean]
#
# Verified: the command sequence below is the same CMake configure/build that
# the Linux CI runs for the library itself (see docs/how-to/build-and-test.md);
# the xcodebuild -create-xcframework step has NOT been run in this repository,
# because it needs macOS and Xcode. Treat the framework output as unverified
# until it has been built on a Mac.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUTPUT_DIR="$ROOT/dist"
CLEAN=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --output-dir)
      OUTPUT_DIR="$2"
      shift 2
      ;;
    --no-clean)
      CLEAN=0
      shift
      ;;
    -h|--help)
      sed -n '2,30p' "${BASH_SOURCE[0]}"
      exit 0
      ;;
    *)
      echo "unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "build_xcframework.sh: this needs macOS and Xcode; found $(uname -s)." >&2
  echo "  On Linux, build and test the engine with CMake instead:" >&2
  echo "    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j" >&2
  exit 1
fi
if ! command -v xcodebuild >/dev/null 2>&1; then
  echo "build_xcframework.sh: xcodebuild not found; install the Xcode command line tools." >&2
  exit 1
fi

VERSION="$(sed -n 's/^  VERSION \([0-9.]*\)$/\1/p' "$ROOT/CMakeLists.txt" | head -1)"
if [[ -z "$VERSION" ]]; then
  echo "build_xcframework.sh: could not read the project version from CMakeLists.txt" >&2
  exit 1
fi

FRAMEWORK="$OUTPUT_DIR/XylovaneBridge.xcframework"
WORK="$OUTPUT_DIR/xcf-build"
rm -rf "$FRAMEWORK"
if [[ "$CLEAN" -eq 1 ]]; then
  rm -rf "$WORK"
fi
mkdir -p "$OUTPUT_DIR" "$WORK"

# One configure+build per platform. Tests and the CLI are off: this ships the
# bridge only. LTO is on because the framework is a release artefact.
build_platform() {
  local name="$1"
  shift
  local build_dir="$WORK/$name"
  echo "==> building libxylovane_bridge for $name"
  cmake -S "$ROOT" -B "$build_dir" \
    -DCMAKE_BUILD_TYPE=Release \
    -DXYLOVANE_BUILD_TESTS=OFF \
    -DXYLOVANE_BUILD_BENCHMARKS=OFF \
    -DXYLOVANE_BUILD_BRIDGE=ON \
    -DXYLOVANE_ENABLE_LTO=ON \
    -DXYLOVANE_PROJECT_VERSION="$VERSION" \
    "$@"
  cmake --build "$build_dir" --target xylovane_bridge -j "$(sysctl -n hw.ncpu)"
}

build_macos() {
  build_platform macos-arm64 \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0
}

build_ios() {
  build_platform ios-arm64 \
    -DCMAKE_SYSTEM_NAME=iOS \
    -DCMAKE_OSX_SYSROOT=iphoneos \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=17.0 \
    -DXYLOVANE_NATIVE_ARCH=OFF
}

build_macos
build_ios

# Headers the Swift module needs travel with the library: the public header,
# the engine headers it includes, and the module map that names the module
# CXylovaneBridge.
HEADERS="$WORK/headers"
rm -rf "$HEADERS"
mkdir -p "$HEADERS"
cp "$ROOT/include/module.modulemap" "$HEADERS/"
cp -R "$ROOT/include/xylovane_bridge" "$HEADERS/"
cp -R "$ROOT/include/xylovane" "$HEADERS/"

echo "==> folding both slices into $FRAMEWORK"
xcodebuild -create-xcframework \
  -library "$WORK/macos-arm64/libxylovane_bridge.a" -headers "$HEADERS" \
  -library "$WORK/ios-arm64/libxylovane_bridge.a" -headers "$HEADERS" \
  -output "$FRAMEWORK"

echo
echo "built: $FRAMEWORK"
echo "version: $VERSION"
echo "next: open app/project.yml with XcodeGen, or add the framework to an Xcode target"
echo "      with 'C++ and Objective-C Interoperability' enabled."
