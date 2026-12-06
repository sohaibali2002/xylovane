// Deterministic, allocation-free memory primitives.
//
// Two pieces live here:
//
//   ArenaAllocator  a bump allocator over one upfront block. Everything a
//                   backtest needs (scratch indicator columns, the equity
//                   curve, order slots, latency samples) is sized and claimed
//                   once before the simulation starts, so the hot loops never
//                   reach the general-purpose allocator. reset() rewinds the
//                   arena, which makes repeated runs byte-for-byte identical
//                   because the same addresses are reused.
//
//   SPSCRingBuffer  a single-producer / single-consumer lock-free queue. The
//                   engine uses it as the pending-order inbox: one side stages
//                   orders, the other releases them once their simulated
//                   network latency has elapsed. No locks, no allocation, and
//                   the producer and consumer indices sit in separate cache
//                   lines so neither side pulls the other's line back and
//                   forth (false sharing).
//
// Neither type is used by portfolio accounting: accounting allocates nothing
// and calls neither of these after the run starts.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

#include "xylovane/aligned.hpp"
#include "xylovane/platform.hpp"

namespace xylovane {

// Apple M-series cores: 128 B lines. Keeping the pad at 128 on every target
// costs a little space and removes a class of "works on x86, drifts on arm64"
// timing differences from the ring buffer.
inline constexpr std::size_t kFalseSharingPad = 128;

// --------------------------------------------------------------- arena ----
namespace arena_detail {
// `new (align) std::byte[n]` must be paired with the aligned form of
// `operator delete[]`; the default deleter of std::unique_ptr<std::byte[]>
// would call the unaligned one (undefined behaviour whenever the alignment
// exceeds the default, which ASan confirms).
struct AlignedArrayDeleter {
  std::size_t alignment = kCacheLineSize;
  void operator()(std::byte* p) const noexcept {
    if (p != nullptr) ::operator delete[](p, std::align_val_t{alignment});
  }
};
}  // namespace arena_detail

class ArenaAllocator {
 public:
  // One contiguous block, aligned to `block_alignment`. `bytes` is the hard
  // ceiling: an allocation that does not fit returns an empty span / nullptr
  // and bumps failure_count(); it never falls back to the global allocator.
  explicit ArenaAllocator(std::size_t bytes,
                          std::size_t block_alignment = kCacheLineSize)
      : capacity_(bytes), alignment_(block_alignment) {
    if (bytes == 0) return;
    void* raw = ::operator new[](bytes, std::align_val_t{block_alignment},
                                 std::nothrow);
    if (raw == nullptr) {
      capacity_ = 0;  // reported through capacity() == 0; the engine fails
                      // cleanly instead of terminating
      return;
    }
    base_ = static_cast<std::byte*>(raw);
    // Belt and braces: aligned operator new already guarantees it.
    if (!is_aligned(base_, block_alignment)) {
      ::operator delete[](raw, std::align_val_t{block_alignment});
      base_ = nullptr;
      capacity_ = 0;
      return;
    }
    block_ = BlockPtr(base_, arena_detail::AlignedArrayDeleter{block_alignment});
  }

  ~ArenaAllocator() = default;
  ArenaAllocator(const ArenaAllocator&) = delete;
  ArenaAllocator& operator=(const ArenaAllocator&) = delete;

  ArenaAllocator(ArenaAllocator&& other) noexcept
      : block_(std::move(other.block_)),
        base_(std::exchange(other.base_, nullptr)),
        capacity_(std::exchange(other.capacity_, 0)),
        offset_(std::exchange(other.offset_, 0)),
        peak_(std::exchange(other.peak_, 0)),
        alignment_(other.alignment_) {}

  ArenaAllocator& operator=(ArenaAllocator&& other) noexcept {
    if (this != &other) {
      block_ = std::move(other.block_);
      base_ = std::exchange(other.base_, nullptr);
      capacity_ = std::exchange(other.capacity_, 0);
      offset_ = std::exchange(other.offset_, 0);
      peak_ = std::exchange(other.peak_, 0);
      alignment_ = other.alignment_;
    }
    return *this;
  }

  // Raw claim. `alignment` must be a power of two. Returns nullptr when the
  // arena is exhausted or unallocated; caller decides how to fail.
  [[nodiscard]] void* allocate(std::size_t bytes,
                               std::size_t alignment = kCacheLineSize) noexcept {
    if (base_ == nullptr || alignment == 0 || (alignment & (alignment - 1)) != 0) {
      ++failures_;
      return nullptr;
    }
    const std::size_t start = align_up(offset_, alignment);
    if (start > capacity_ || bytes > capacity_ - start) {
      ++failures_;
      return nullptr;
    }
    void* const p = base_ + start;
    offset_ = start + bytes;
    if (offset_ > peak_) peak_ = offset_;
    ++allocations_;
    return p;
  }

  // Typed claim for `count` default-constructed elements (zero-filled for
  // trivial types so a run never reads uninitialised memory). Empty span on
  // exhaustion.
  template <class T>
  [[nodiscard]] std::span<T> allocate_array(std::size_t count) noexcept {
    if (count == 0) return {};
    static_assert(std::is_trivially_destructible_v<T>,
                  "arena memory is never destructed; store plain data only");
    void* const p = allocate(count * sizeof(T), alignof(T) > kCacheLineSize
                                                    ? alignof(T)
                                                    : kCacheLineSize);
    if (p == nullptr) return {};
    if constexpr (std::is_trivially_copyable_v<T>) {
      std::memset(p, 0, count * sizeof(T));
    }
    return std::span<T>(static_cast<T*>(p), count);
  }

  // Rewind without releasing: the next run reuses the same addresses.
  void reset() noexcept { offset_ = 0; }

  [[nodiscard]] bool valid() const noexcept { return base_ != nullptr; }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::size_t used() const noexcept { return offset_; }
  [[nodiscard]] std::size_t peak() const noexcept { return peak_; }
  [[nodiscard]] std::size_t available() const noexcept {
    return capacity_ - offset_;
  }
  [[nodiscard]] std::size_t allocations() const noexcept { return allocations_; }
  [[nodiscard]] std::size_t failures() const noexcept { return failures_; }

 private:
  using BlockPtr =
      std::unique_ptr<std::byte[], arena_detail::AlignedArrayDeleter>;
  BlockPtr block_{};
  std::byte* base_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t offset_ = 0;
  std::size_t peak_ = 0;
  std::size_t allocations_ = 0;
  std::size_t failures_ = 0;
  std::size_t alignment_ = kCacheLineSize;
};

// ---------------------------------------------------------- SPSC ring -----
// Capacity must be a power of two. The indices are monotonic counters that are
// never reset, so full and empty stay distinguishable without wasting a slot:
// full is tail - head == Capacity, empty is tail == head. All Capacity slots
// are usable.
//
// Memory order: the producer publishes an element with a release store on
// tail_, the consumer observes it with an acquire load; and symmetrically for
// head_. A slot is written before the release publish and read only after the
// acquire, so no slot is ever touched by both sides at once.
template <class T, std::size_t Capacity>
class SPSCRingBuffer {
 public:
  static_assert(Capacity >= 2, "a ring buffer needs at least two slots");
  static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
  static_assert(std::is_trivially_copyable_v<T>,
                "slots are memcpy'd; keep the payload POD");

  SPSCRingBuffer() = default;
  SPSCRingBuffer(const SPSCRingBuffer&) = delete;
  SPSCRingBuffer& operator=(const SPSCRingBuffer&) = delete;

  // Producer side. Returns false when full; the caller keeps the item.
  [[nodiscard]] bool try_push(const T& value) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    const std::size_t head = head_.load(std::memory_order_acquire);
    if (tail - head == Capacity) return false;
    slots_[tail & kMask] = value;
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  // Producer side, no room check. Only valid when the caller has already
  // established there is space (engine: staged orders are bounded).
  void push_unchecked(const T& value) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    slots_[tail & kMask] = value;
    tail_.store(tail + 1, std::memory_order_release);
  }

  // Consumer side. Returns false when empty.
  [[nodiscard]] bool try_pop(T& out) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    if (head == tail) return false;
    out = slots_[head & kMask];
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  // Consumer side: look at the oldest element without removing it.
  [[nodiscard]] const T* peek() const noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    if (head == tail) return nullptr;
    return &slots_[head & kMask];
  }

  [[nodiscard]] bool empty() const noexcept {
    return head_.load(std::memory_order_acquire) ==
           tail_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool full() const noexcept {
    return tail_.load(std::memory_order_acquire) -
               head_.load(std::memory_order_acquire) ==
           Capacity;
  }
  [[nodiscard]] std::size_t size() const noexcept {
    return tail_.load(std::memory_order_acquire) -
           head_.load(std::memory_order_acquire);
  }
  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

 private:
  static constexpr std::size_t kMask = Capacity - 1;

  // Each index gets its own 128 B island: producer and consumer never write
  // the same cache line.
  alignas(kFalseSharingPad) std::atomic<std::size_t> head_{0};
  alignas(kFalseSharingPad) std::atomic<std::size_t> tail_{0};
  alignas(kCacheLine) T slots_[Capacity]{};
};

}  // namespace xylovane
