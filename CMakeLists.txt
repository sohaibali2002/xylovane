cmake_minimum_required(VERSION 3.24)
project(xylovane
  VERSION 0.4.0
  DESCRIPTION "Xylovane: cache-local quantitative backtesting engine"
  LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(XYLOVANE_BUILD_TESTS       "Build the verification suite"             ON)
option(XYLOVANE_BUILD_BENCHMARKS  "Build the CLI benchmark runner"           ON)
option(XYLOVANE_BUILD_BRIDGE      "Build the Swift C++ interop library"      ON)
option(XYLOVANE_ENABLE_LTO        "Enable link-time optimisation"            ON)
option(XYLOVANE_NATIVE_ARCH       "Tune for the build host processor"        ON)
option(XYLOVANE_WARNINGS_AS_ERRORS "Treat warnings as errors"                OFF)
option(XYLOVANE_ENABLE_SANITIZERS "Build with Address + UB sanitizers"       OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CheckCXXCompilerFlag)

# ---------------------------------------------------------------------------
# Platform flags: Apple Silicon first, portable elsewhere
# ---------------------------------------------------------------------------
set(XYLOVANE_PLATFORM_FLAGS "")
set(XYLOVANE_APPLE_SILICON FALSE)

if(APPLE)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" OR CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
    set(XYLOVANE_APPLE_SILICON TRUE)
    if(XYLOVANE_NATIVE_ARCH)
      check_cxx_compiler_flag("-mcpu=native" XYLOVANE_HAS_MCPU_NATIVE)
    endif()
    if(XYLOVANE_HAS_MCPU_NATIVE)
      list(APPEND XYLOVANE_PLATFORM_FLAGS -mcpu=native)
    else()
      # Deterministic fallback for cross builds / older toolchains.
      list(APPEND XYLOVANE_PLATFORM_FLAGS -mcpu=apple-m1)
    endif()
    list(APPEND XYLOVANE_PLATFORM_FLAGS -fno-math-errno)
  elseif(XYLOVANE_NATIVE_ARCH)
    check_cxx_compiler_flag("-march=native" XYLOVANE_HAS_MARCH_NATIVE)
    if(XYLOVANE_HAS_MARCH_NATIVE)
      list(APPEND XYLOVANE_PLATFORM_FLAGS -march=native)
    endif()
  endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|aarch64|arm64")
  if(XYLOVANE_NATIVE_ARCH)
    check_cxx_compiler_flag("-march=native" XYLOVANE_HAS_MARCH_NATIVE)
    if(XYLOVANE_HAS_MARCH_NATIVE AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      list(APPEND XYLOVANE_PLATFORM_FLAGS -march=native)
    endif()
  endif()
endif()

set(XYLOVANE_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wshadow)
if(XYLOVANE_WARNINGS_AS_ERRORS)
  list(APPEND XYLOVANE_WARNING_FLAGS -Werror)
endif()

add_library(xylovane_build_flags INTERFACE)
target_compile_options(xylovane_build_flags INTERFACE ${XYLOVANE_PLATFORM_FLAGS} ${XYLOVANE_WARNING_FLAGS})
target_compile_definitions(xylovane_build_flags INTERFACE _FILE_OFFSET_BITS=64)

if(XYLOVANE_ENABLE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT XYLOVANE_IPO_OK OUTPUT XYLOVANE_IPO_MSG)
endif()

if(XYLOVANE_ENABLE_SANITIZERS)
  target_compile_options(xylovane_build_flags INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(xylovane_build_flags INTERFACE -fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# Core library
# ---------------------------------------------------------------------------
add_library(xylovane STATIC
  src/crc32c.cpp
  src/data_store.cpp
  src/engine.cpp
  src/indicators.cpp
  src/portfolio.cpp
  src/strategy_ast.cpp
  src/sweep.cpp
  src/validation.cpp
  src/synthetic.cpp
  src/thread_pool.cpp
)
add_library(xylovane::xylovane ALIAS xylovane)

target_include_directories(xylovane PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_link_libraries(xylovane PUBLIC xylovane_build_flags)

# Apple Accelerate (vDSP / BLAS) is linked here; the kernels land in phase 3.
if(XYLOVANE_APPLE_SILICON)
  find_library(XYLOVANE_ACCELERATE_FRAMEWORK Accelerate REQUIRED)
  target_link_libraries(xylovane PUBLIC ${XYLOVANE_ACCELERATE_FRAMEWORK})
endif()

# Generation is pure synthetic-data maths: fast-math is safe and confined to it.
if(NOT XYLOVANE_ENABLE_SANITIZERS)
  set_source_files_properties(src/synthetic.cpp PROPERTIES COMPILE_OPTIONS "-ffast-math")
endif()

if(XYLOVANE_ENABLE_LTO AND XYLOVANE_IPO_OK)
  set_property(TARGET xylovane PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

# ---------------------------------------------------------------------------
# Swift interop bridge (dynamic library + module map)
# ---------------------------------------------------------------------------
if(XYLOVANE_BUILD_BRIDGE)
  add_library(xylovane_bridge SHARED bridge/EngineBridge.cpp)
  add_library(xylovane::bridge ALIAS xylovane_bridge)
  target_include_directories(xylovane_bridge PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  )
  target_link_libraries(xylovane_bridge PRIVATE xylovane xylovane_build_flags)
  # bridge_version() reports this string, so it cannot drift from the project.
  target_compile_definitions(xylovane_bridge PRIVATE
    XYLOVANE_PROJECT_VERSION="${PROJECT_VERSION}")
  set_target_properties(xylovane_bridge PROPERTIES
    OUTPUT_NAME xylovane_bridge
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
  )
  if(XYLOVANE_ENABLE_LTO AND XYLOVANE_IPO_OK)
    set_property(TARGET xylovane_bridge PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  endif()
  if(APPLE)
    set_target_properties(xylovane_bridge PROPERTIES
      BUILD_WITH_INSTALL_RPATH ON
      INSTALL_RPATH "@loader_path"
    )
  endif()
endif()

# ---------------------------------------------------------------------------
# CLI benchmark runner
# ---------------------------------------------------------------------------
if(XYLOVANE_BUILD_BENCHMARKS)
  add_executable(xylovane_cli benchmarks/bench_ingest.cpp)
  target_link_libraries(xylovane_cli PRIVATE xylovane xylovane_build_flags)
  if(XYLOVANE_ENABLE_LTO AND XYLOVANE_IPO_OK)
    set_property(TARGET xylovane_cli PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  endif()
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(XYLOVANE_BUILD_TESTS)
  enable_testing()
  add_executable(xylovane_tests
    tests/test_main.cpp
    tests/test_format.cpp
    tests/test_data_store.cpp
    tests/test_synthetic.cpp
    tests/test_memory.cpp
    tests/test_indicators.cpp
    tests/test_portfolio.cpp
    tests/test_engine.cpp
    tests/test_thread_pool.cpp
    tests/test_strategy_ast.cpp
    tests/test_sweep.cpp
    tests/test_validation.cpp
  )
  target_link_libraries(xylovane_tests PRIVATE xylovane xylovane_build_flags)
  # The bridge is the surface the Swift app trusts; its own tests link the
  # shared library so the exported C++ boundary is exercised, not recompiled.
  if(XYLOVANE_BUILD_BRIDGE)
    target_sources(xylovane_tests PRIVATE tests/test_bridge.cpp)
    target_link_libraries(xylovane_tests PRIVATE xylovane_bridge)
  endif()
  add_test(NAME xylovane_tests COMMAND xylovane_tests)
endif()

# ---------------------------------------------------------------------------
# Install: Swift consumes include/ (headers) + module.modulemap
# ---------------------------------------------------------------------------
install(TARGETS xylovane
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib)
if(XYLOVANE_BUILD_BRIDGE)
  install(TARGETS xylovane_bridge LIBRARY DESTINATION lib)
endif()
install(DIRECTORY include/xylovane DESTINATION include)
install(DIRECTORY include/xylovane_bridge DESTINATION include)

message(STATUS "xylovane: build type ${CMAKE_BUILD_TYPE}, C++${CMAKE_CXX_STANDARD}, Apple Silicon=${XYLOVANE_APPLE_SILICON}")
message(STATUS "xylovane: platform flags ${XYLOVANE_PLATFORM_FLAGS}")
