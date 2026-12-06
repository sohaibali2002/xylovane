// Cache-aligned storage primitives.
//
// Every column of a dataset, every per-thread scratch buffer and every
// progress counter lives on a cache-line boundary to keep streaming reads on
// whole lines and to stop neighbouring thread state from sharing one.
#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include "xylovane/platform.hpp"

namespace xylovane {

inline constexpr std::size_t kCacheLineSize = kCacheLine;

constexpr std::size_t align_up(std::size_t value, std::size_t alignment) noexcept {
  return (value + alignment - 1) & ~(alignment - 1);
}

inline bool is_aligned(const void* ptr, std::size_t alignment = kCacheLineSize) noexcept {
  return (reinterpret_cast<std::uintptr_t>(ptr) & (alignment - 1)) == 0;
}

// Allocator that guarantees `Alignment` for every block. std::vector keeps its
// elements contiguous, so the guarantee is transitive for the whole column.
template <class T, std::size_t Alignment = kCacheLineSize>
struct AlignedAllocator {
  using value_type = T;
  using size_type = std::size_t;
  using difference_type = std::ptrdiff_t;
  using propagate_on_container_move_assignment = std::true_type;
  using is_always_equal = std::true_type;

  static constexpr std::size_t alignment =
      Alignment < alignof(T) ? alignof(T) : Alignment;

  AlignedAllocator() noexcept = default;
  template <class U>
  AlignedAllocator(const AlignedAllocator<U, Alignment>&) noexcept {}

  [[nodiscard]] T* allocate(std::size_t n) {
    const std::size_t bytes = (n == 0 ? 1 : n) * sizeof(T);
    return static_cast<T*>(::operator new(bytes, std::align_val_t{alignment}));
  }

  void deallocate(T* ptr, std::size_t) noexcept {
    ::operator delete(ptr, std::align_val_t{alignment});
  }

  template <class U>
  struct rebind {
    using other = AlignedAllocator<U, Alignment>;
  };
};

template <class T, class U, std::size_t A>
bool operator==(const AlignedAllocator<T, A>&, const AlignedAllocator<U, A>&) noexcept {
  return true;
}
template <class T, class U, std::size_t A>
bool operator!=(const AlignedAllocator<T, A>&, const AlignedAllocator<U, A>&) noexcept {
  return false;
}

template <class T, std::size_t Alignment = kCacheLineSize>
using AlignedVector = std::vector<T, AlignedAllocator<T, Alignment>>;

// Alias kept short for column buffers.
template <class T>
using AlignedBuffer = AlignedVector<T>;

// Keeps one mutable value (usually a counter or a histogram) in its own cache
// line so concurrent writers never invalidate each other's line.
template <class T>
struct alignas(kCacheLineSize) CacheLinePadded {
  static_assert(sizeof(T) < kCacheLineSize,
                "CacheLinePadded is for small state; larger objects already span lines");
  T value;
  char padding[kCacheLineSize - sizeof(T)];
};

}  // namespace xylovane
