// Work-stealing pool behaviour.
//
// These tests deliberately go through the public API only: what has to hold is
// that every submitted job runs exactly once, that a parallel loop covers every
// chunk exactly once, that cancellation drains instead of hanging, and that two
// runs of the same parallel loop produce identical results.
#include <atomic>
#include <cstdint>
#include <numeric>
#include <vector>

#include "xylovane/thread_pool.hpp"

#include "test_framework.hpp"

namespace {

struct Counter {
  std::atomic<std::uint64_t> value{0};
  std::atomic<std::uint64_t> max_seen{0};
};

void bump(void* arg) noexcept {
  auto* counter = static_cast<Counter*>(arg);
  counter->value.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

XYLOVANE_TEST(pool_runs_every_submitted_job_exactly_once) {
  xylovane::ThreadPool pool(4);
  constexpr std::uint64_t kJobs = 5000;
  Counter counter;
  for (std::uint64_t i = 0; i < kJobs; ++i) {
    XYLOVANE_REQUIRE(pool.submit(&bump, &counter));
  }
  pool.wait_idle();
  XYLOVANE_CHECK_EQ(counter.value.load(), kJobs);
  XYLOVANE_CHECK_EQ(pool.submitted_jobs(), kJobs);
  XYLOVANE_CHECK_EQ(pool.completed_jobs(), kJobs);
}

XYLOVANE_TEST(pool_parallel_for_covers_every_chunk_once) {
  xylovane::ThreadPool pool(4);
  constexpr std::uint64_t kChunks = 2000;
  std::vector<std::atomic<std::uint32_t>> hits(kChunks);
  for (auto& hit : hits) hit.store(0);
  pool.parallel_for(kChunks, [&hits](std::uint64_t chunk) {
    hits[chunk].fetch_add(1, std::memory_order_relaxed);
  });
  for (std::uint64_t c = 0; c < kChunks; ++c) {
    XYLOVANE_CHECK_EQ(hits[c].load(), std::uint32_t{1});
  }
  XYLOVANE_CHECK_EQ(pool.completed_jobs(), kChunks);
}

XYLOVANE_TEST(pool_results_do_not_depend_on_completion_order) {
  // The sweep relies on this: each job writes only its own slot, so the array
  // must be bit-identical no matter which worker finished first.
  xylovane::ThreadPool pool(4);
  constexpr std::uint64_t kChunks = 513;  // odd: leaves an uneven tail
  std::vector<std::uint64_t> first(kChunks, 0);
  std::vector<std::uint64_t> second(kChunks, 0);
  const auto fill = [kChunks](std::vector<std::uint64_t>& out) {
    return [&out, kChunks](std::uint64_t chunk) {
      out[chunk] = chunk * 6364136223846793005ull + 17;
    };
  };
  pool.parallel_for(kChunks, fill(first));
  pool.parallel_for(kChunks, fill(second));
  XYLOVANE_CHECK(first == second);
  XYLOVANE_CHECK_EQ(first[0], std::uint64_t{17});
  XYLOVANE_CHECK_EQ(first[kChunks - 1], (kChunks - 1) * 6364136223846793005ull + 17);
}

XYLOVANE_TEST(pool_cancellation_refuses_work_and_still_drains) {
  xylovane::ThreadPool pool(2);
  Counter counter;
  pool.request_cancel();
  XYLOVANE_CHECK(pool.cancel_requested());
  XYLOVANE_CHECK(!pool.submit(&bump, &counter));  // refused, not queued
  pool.wait_idle();                                // must not hang
  XYLOVANE_CHECK_EQ(counter.value.load(), std::uint64_t{0});
  XYLOVANE_CHECK_EQ(pool.submitted_jobs(), std::uint64_t{0});

  pool.clear_cancel();
  XYLOVANE_CHECK(!pool.cancel_requested());
  XYLOVANE_CHECK(pool.submit(&bump, &counter));
  pool.wait_idle();
  XYLOVANE_CHECK_EQ(counter.value.load(), std::uint64_t{1});
}

XYLOVANE_TEST(pool_parallel_for_inside_a_job_runs_inline) {
  // A job that submits more work would deadlock if it waited for its own
  // worker; the pool detects the worker thread and runs the loop inline.
  xylovane::ThreadPool pool(2);
  std::atomic<std::uint64_t> total{0};
  struct Ctx {
    std::atomic<std::uint64_t>* total;
    xylovane::ThreadPool* pool;
  } ctx{&total, &pool};
  pool.submit(
      [](void* arg) noexcept {
        auto* c = static_cast<Ctx*>(arg);
        c->pool->parallel_for(64, [c](std::uint64_t chunk) {
          c->total->fetch_add(chunk + 1, std::memory_order_relaxed);
        });
      },
      &ctx);
  pool.wait_idle();
  // sum(1..64)
  XYLOVANE_CHECK_EQ(total.load(), std::uint64_t{64 * 65 / 2});
}

XYLOVANE_TEST(pool_worker_index_is_only_valid_on_workers) {
  XYLOVANE_CHECK_EQ(xylovane::ThreadPool::worker_index(),
                    xylovane::kNotAPoolWorker);
  xylovane::ThreadPool pool(2);
  std::atomic<std::uint32_t> seen{xylovane::kNotAPoolWorker};
  std::atomic<std::uint32_t> seen_count{0};
  struct Ctx {
    std::atomic<std::uint32_t>* seen;
    std::atomic<std::uint32_t>* count;
  } ctx{&seen, &seen_count};
  pool.submit(
      [](void* arg) noexcept {
        auto* c = static_cast<Ctx*>(arg);
        c->seen->store(xylovane::ThreadPool::worker_index());
        // Same worker, second job: one index per thread.
        c->count->fetch_add(1);
      },
      &ctx);
  pool.wait_idle();
  XYLOVANE_CHECK(seen.load() != xylovane::kNotAPoolWorker);
  XYLOVANE_CHECK(seen.load() < pool.size());
}

XYLOVANE_TEST(pool_parallel_for_with_zero_chunks_is_a_no_op) {
  xylovane::ThreadPool pool(2);
  pool.parallel_for(0, [](std::uint64_t) { XYLOVANE_CHECK(false); });
  pool.wait_idle();
  XYLOVANE_CHECK(true);
}

XYLOVANE_TEST(pool_repeated_batches_keep_counters_consistent) {
  // Regression guard for the futex park: a worker that misses a wakeup would
  // leave outstanding_ stuck and hang wait_idle on a later batch.
  xylovane::ThreadPool pool(3);
  Counter counter;
  for (int round = 0; round < 20; ++round) {
    for (int i = 0; i < 50; ++i) XYLOVANE_REQUIRE(pool.submit(&bump, &counter));
    pool.wait_idle();
  }
  XYLOVANE_CHECK_EQ(counter.value.load(), std::uint64_t{1000});
  XYLOVANE_CHECK_EQ(pool.completed_jobs(), pool.submitted_jobs());
}
