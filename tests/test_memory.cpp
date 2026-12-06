// Arena allocator and SPSC ring buffer.
#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "xylovane/memory.hpp"

#include "test_framework.hpp"

XYLOVANE_TEST(arena_hands_out_aligned_non_overlapping_blocks) {
  xylovane::ArenaAllocator arena(1 << 16);
  XYLOVANE_REQUIRE(arena.valid());
  XYLOVANE_CHECK_EQ(arena.capacity(), std::size_t{1} << 16);
  XYLOVANE_CHECK_EQ(arena.used(), std::size_t{0});

  void* a = arena.allocate(100);
  void* b = arena.allocate(7);
  XYLOVANE_REQUIRE(a != nullptr && b != nullptr);
  XYLOVANE_CHECK(xylovane::is_aligned(a));
  XYLOVANE_CHECK(xylovane::is_aligned(b));
  // Blocks may not overlap: `b` starts after the 128-byte-rounded `a`.
  XYLOVANE_CHECK(static_cast<char*>(b) >= static_cast<char*>(a) + 100);

  const std::span<double> values = arena.allocate_array<double>(64);
  XYLOVANE_REQUIRE(values.size() == 64);
  XYLOVANE_CHECK(xylovane::is_aligned(values.data()));
  // Zeroed on claim, so a run never reads uninitialised memory.
  double total = 0.0;
  for (double v : values) total += v;
  XYLOVANE_CHECK_EQ(total, 0.0);
}

XYLOVANE_TEST(arena_reports_exhaustion_without_allocating_elsewhere) {
  xylovane::ArenaAllocator arena(256);
  void* first = arena.allocate(200);
  XYLOVANE_REQUIRE(first != nullptr);
  XYLOVANE_CHECK(arena.allocate(200) == nullptr);
  XYLOVANE_CHECK_EQ(arena.failures(), std::size_t{1});
  XYLOVANE_CHECK(arena.allocate_array<double>(1024).empty());
  // Rewinding makes the same room available again.
  arena.reset();
  XYLOVANE_CHECK_EQ(arena.used(), std::size_t{0});
  XYLOVANE_CHECK(arena.allocate(200) == first);
}

XYLOVANE_TEST(arena_survives_move) {
  xylovane::ArenaAllocator source(1024);
  void* block = source.allocate(64);
  XYLOVANE_REQUIRE(block != nullptr);
  xylovane::ArenaAllocator moved(std::move(source));
  XYLOVANE_CHECK(moved.valid());
  XYLOVANE_CHECK_EQ(moved.used(), std::size_t{64});
  XYLOVANE_CHECK(!source.valid());
  XYLOVANE_CHECK(source.allocate(8) == nullptr);
}

XYLOVANE_TEST(ring_buffer_preserves_fifo_order) {
  xylovane::SPSCRingBuffer<std::uint64_t, 8> ring;
  XYLOVANE_CHECK(ring.empty());
  XYLOVANE_CHECK(!ring.full());

  for (std::uint64_t i = 0; i < 7; ++i) {
    XYLOVANE_CHECK(ring.try_push(i * 10));
  }
  XYLOVANE_CHECK_EQ(ring.size(), std::size_t{7});
  // One slot is the full/empty sentinel: 8 slots hold 8 items here because
  // size() counts them all; the next push must fail only at Capacity.
  XYLOVANE_CHECK(ring.try_push(70));
  XYLOVANE_CHECK(!ring.try_push(80));
  XYLOVANE_CHECK_EQ(ring.size(), std::size_t{8});

  std::uint64_t value = 0;
  for (std::uint64_t i = 0; i < 8; ++i) {
    XYLOVANE_REQUIRE(ring.try_pop(value));
    XYLOVANE_CHECK_EQ(value, i * 10);
  }
  XYLOVANE_CHECK(!ring.try_pop(value));
  XYLOVANE_CHECK(ring.empty());
}

XYLOVANE_TEST(ring_buffer_peek_does_not_consume) {
  xylovane::SPSCRingBuffer<int, 4> ring;
  XYLOVANE_CHECK(ring.peek() == nullptr);
  XYLOVANE_CHECK(ring.try_push(42));
  const int* head = ring.peek();
  XYLOVANE_REQUIRE(head != nullptr);
  XYLOVANE_CHECK_EQ(*head, 42);
  XYLOVANE_CHECK_EQ(ring.size(), std::size_t{1});
}

XYLOVANE_TEST(ring_buffer_carries_every_item_across_threads) {
  // 200k items through a 1024-slot ring: the producer spins while full, the
  // consumer while empty. Nothing may be lost, duplicated or reordered.
  constexpr std::uint64_t kItems = 200'000;
  xylovane::SPSCRingBuffer<std::uint64_t, 1024> ring;
  std::atomic<bool> producer_done{false};

  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kItems; ++i) {
      while (!ring.try_push(i)) std::this_thread::yield();
    }
    producer_done.store(true, std::memory_order_release);
  });

  std::uint64_t expected = 0;
  std::uint64_t received = 0;
  std::uint64_t value = 0;
  while (received < kItems) {
    if (ring.try_pop(value)) {
      if (value != expected) break;
      ++expected;
      ++received;
    } else if (producer_done.load(std::memory_order_acquire) && ring.empty()) {
      break;
    } else {
      std::this_thread::yield();
    }
  }
  producer.join();
  XYLOVANE_CHECK_EQ(received, kItems);
  XYLOVANE_CHECK_EQ(expected, kItems);
  XYLOVANE_CHECK(ring.empty());
}
