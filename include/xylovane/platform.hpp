// Platform detection and hot-path annotations.
//
// The engine targets Apple Silicon (arm64, macOS). Everything that is
// architecture specific is guarded here so the same sources still build and
// run on a portable fallback path (used by CI and by the Linux development
// host). No code outside this header may test the architecture directly.
#pragma once

#include <cstddef>
#include <cstdint>

// ---------------------------------------------------------------- arch ----
#if defined(__aarch64__) || defined(_M_ARM64)
#  define XYLOVANE_ARCH_ARM64 1
#else
#  define XYLOVANE_ARCH_ARM64 0
#endif

#if defined(__x86_64__) || defined(_M_X64)
#  define XYLOVANE_ARCH_X86_64 1
#else
#  define XYLOVANE_ARCH_X86_64 0
#endif

#if defined(__APPLE__)
#  include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && XYLOVANE_ARCH_ARM64
#  define XYLOVANE_APPLE_SILICON 1
#else
#  define XYLOVANE_APPLE_SILICON 0
#endif

// --------------------------------------------------------------- simd -----
#if XYLOVANE_ARCH_ARM64 && (defined(__ARM_NEON) || defined(__ARM_NEON__))
#  define XYLOVANE_HAS_NEON 1
#else
#  define XYLOVANE_HAS_NEON 0
#endif

#if defined(__ARM_FEATURE_CRC32)
#  define XYLOVANE_HAS_ARM_CRC32 1
#else
#  define XYLOVANE_HAS_ARM_CRC32 0
#endif

#if XYLOVANE_ARCH_X86_64 && defined(__SSE4_2__)
#  define XYLOVANE_HAS_X86_CRC32 1
#else
#  define XYLOVANE_HAS_X86_CRC32 0
#endif

#if XYLOVANE_APPLE_SILICON && defined(__has_include)
#  if __has_include(<Accelerate/Accelerate.h>)
#    define XYLOVANE_HAS_ACCELERATE 1
#  endif
#endif
#ifndef XYLOVANE_HAS_ACCELERATE
#  define XYLOVANE_HAS_ACCELERATE 0
#endif

// ------------------------------------------------------------- layout -----
// Apple M-series cores expose 128 B L1D cache lines with 64 B sectors; x86 and
// other targets use 64 B. Storage alignment uses the larger of the two so a
// dataset written for one machine stays optimally laid out on the other.
#if XYLOVANE_APPLE_SILICON
#  define XYLOVANE_CACHE_LINE 128
#else
#  define XYLOVANE_CACHE_LINE 64
#endif

// ---------------------------------------------------------- annotations ---
#if defined(__GNUC__) || defined(__clang__)
#  define XYLOVANE_LIKELY(x)   __builtin_expect(!!(x), 1)
#  define XYLOVANE_UNLIKELY(x) __builtin_expect(!!(x), 0)
#  define XYLOVANE_FORCE_INLINE inline __attribute__((always_inline))
#  define XYLOVANE_NOINLINE __attribute__((noinline))
#  define XYLOVANE_RESTRICT __restrict__
#  define XYLOVANE_HOT __attribute__((hot))
#  define XYLOVANE_COLD __attribute__((cold))
#else
#  define XYLOVANE_LIKELY(x)   (x)
#  define XYLOVANE_UNLIKELY(x) (x)
#  define XYLOVANE_FORCE_INLINE inline
#  define XYLOVANE_NOINLINE
#  define XYLOVANE_RESTRICT
#  define XYLOVANE_HOT
#  define XYLOVANE_COLD
#endif

namespace xylovane {

// Software prefetch hint: rw = 0 read, 1 write.
XYLOVANE_FORCE_INLINE void prefetch_read(const void* p) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  __builtin_prefetch(p, 0, 3);
#else
  (void)p;
#endif
}

XYLOVANE_FORCE_INLINE void prefetch_write(const void* p) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  __builtin_prefetch(p, 1, 3);
#else
  (void)p;
#endif
}

// Cache-line size this translation unit was compiled for.
inline constexpr std::size_t kCacheLine = XYLOVANE_CACHE_LINE;

}  // namespace xylovane
