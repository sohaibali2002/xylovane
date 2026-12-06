// Persistent work-stealing thread pool.
//
// Why a pool at all: v0.2 created and joined std::threads for every synthetic
// generation call, which costs tens of microseconds per thread and makes a
// short generation (a few thousand rows) slower than the work itself. Phase 5
// keeps `hardware_concurrency()` workers alive for the life of the process and
// reuses them for generation, grid sweeps and anything else that fans out.
//
// Shape of the design
// -------------------
//   * One bounded lock-free ring per worker. A ring is a MPMC queue in
//     Vyukov's formulation: a per-slot sequence number publishes a job, and
//     producers/consumers claim positions with a CAS, so any thread may submit
//     while any other steals.
//   * Why not the classic Chase-Lev deque: its push and pop must both run on
//     the thread that owns the deque. Here every job is submitted from outside
//     (the CLI, the UI), so an owner-only deque is the wrong shape. The
//     trade-off is honest: the owner drains its own ring first (cache locality)
//     and idle workers steal from other rings, but within a ring the order is
//     FIFO rather than the LIFO a Chase-Lev owner would get.
//   * Jobs are plain (function pointer, void*) pairs. There is no
//     std::function anywhere: submitting a chunk of work allocates nothing.
//     Context objects live in the caller's frame for exactly as long as the
//     wait.
//   * Workers spin briefly, then park on a futex (std::atomic::wait). A
//     process-wide pool therefore costs no CPU when it is idle, which matters
//     because the Swift app keeps the same pool for the session.
//
// Guarantees worth stating
// ------------------------
//   * submit() / parallel_for() must not be called from inside a job on a
//     worker. parallel_for detects that case and runs the loop inline instead
//     of deadlocking.
//   * wait_idle() waits for every job submitted so far. Cancellation makes
//     pending jobs finish immediately (they are counted as completed but not
//     run), so a cancelled sweep's progress reaches its total and the UI never
//     hangs on "running".
//   * Job order of execution is unspecified; results must be indexed by job
//     number, never by completion order. Every user in this repository does
//     that, which is what keeps a sweep bit-for-bit reproducible.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <vector>

#include "xylovane/memory.hpp"  // kFalseSharingPad
#include "xylovane/platform.hpp"

namespace xylovane {

// Returned by worker_index() on a thread that is not one of the pool's workers.
inline constexpr std::uint32_t kNotAPoolWorker = 0xFFFF'FFFFu;

class ThreadPool {
 public:
  using JobFn = void (*)(void*) noexcept;

  // 4096 jobs per worker ring: far above the number of chunks a generation or
  // a sweep submits at once (a 16 GiB dataset at 1 MiB chunks is 16k chunks,
  // and even that is drained continuously rather than all queued at once).
  static constexpr std::size_t kQueueCapacity = 4096;

  // `threads == 0` means std::thread::hardware_concurrency() (never 0).
  explicit ThreadPool(std::uint32_t threads = 0);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  [[nodiscard]] static std::uint32_t default_thread_count() noexcept;

  [[nodiscard]] std::uint32_t size() const noexcept { return count_; }

  // Queue one job. Returns false when cancellation is in effect (the job is
  // not queued) - never blocks on a full ring: the job is pushed to another
  // worker instead, and if every ring is full it is executed inline by the
  // caller, which is a correctness fallback, not the fast path.
  bool submit(JobFn fn, void* arg) noexcept;

  // Block until every job submitted before this call has finished (or been
  // skipped because of cancellation). Never called from a worker.
  void wait_idle() noexcept;

  // Ask workers to abandon queued work. Jobs already running finish; queued
  // jobs are dropped and counted as completed. Re-arm with clear_cancel().
  void request_cancel() noexcept;
  void clear_cancel() noexcept;
  [[nodiscard]] bool cancel_requested() const noexcept {
    return cancel_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint64_t submitted_jobs() const noexcept {
    return submitted_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t completed_jobs() const noexcept {
    return completed_.load(std::memory_order_acquire);
  }

  // The worker index of the calling thread, or kNotAPoolWorker.
  [[nodiscard]] static std::uint32_t worker_index() noexcept;

  // Run fn(chunk) for every chunk in [0, chunks) across the pool and return
  // when all of them have finished. One std::vector of context records is
  // allocated per call (setup cost, not per chunk); the chunks themselves
  // allocate nothing. The callable is taken by value so the context records can
  // simply point at this frame - pass a lightweight lambda, not a large object.
  // If called from a worker, runs inline.
  template <class F>
  void parallel_for(std::uint64_t chunks, F fn) {
    static_assert(std::is_invocable_v<F&, std::uint64_t>,
                  "parallel_for wants a callable taking the chunk index");
    static_assert(std::is_copy_constructible_v<F>, "the callable is copied once");
    if (chunks == 0) return;
    if (count_ <= 1 || worker_index() != kNotAPoolWorker) {
      for (std::uint64_t c = 0; c < chunks; ++c) fn(c);
      return;
    }
    using Call = CallRecord<F>;
    std::vector<Call> calls(static_cast<std::size_t>(chunks));
    for (std::uint64_t c = 0; c < chunks; ++c) calls[c] = Call{&fn, c};
    for (std::uint64_t c = 0; c < chunks; ++c) {
      // submit() returns false only while cancelling; the remaining chunks are
      // then dropped, which matches what a worker would have done.
      if (!submit(&Call::invoke, &calls[static_cast<std::size_t>(c)])) break;
    }
    wait_idle();
  }

 private:
  struct Job {
    JobFn fn = nullptr;
    void* arg = nullptr;
  };

  // One bounded lock-free ring per worker (Vyukov's MPMC queue). Any thread
  // may push; the owning worker pops first and others steal.
  class alignas(kFalseSharingPad) WorkRing {
   public:
    WorkRing() noexcept;
    bool push(Job job) noexcept;    // producer, any thread
    bool pop(Job& out) noexcept;    // consumer: any worker (own ring first)
    bool steal(Job& out) noexcept;  // consumer: a worker that does not own it

   private:
    struct Cell {
      std::atomic<std::uint64_t> sequence{0};
      Job job{};
    };
    bool take(Job& out) noexcept;
    Cell slots_[kQueueCapacity]{};
    alignas(kFalseSharingPad) std::atomic<std::uint64_t> head_{0};  // producers
    alignas(kFalseSharingPad) std::atomic<std::uint64_t> tail_{0};  // consumers
  };

  template <class F>
  struct CallRecord {
    F* fn = nullptr;
    std::uint64_t index = 0;
    static void invoke(void* p) noexcept {
      CallRecord* record = static_cast<CallRecord*>(p);
      (*record->fn)(record->index);
    }
  };

  void worker_main(std::uint32_t index) noexcept;
  bool try_run_one(std::uint32_t self) noexcept;
  void complete_one() noexcept;
  void notify_workers() noexcept;

  std::uint32_t count_ = 0;
  WorkRing* rings_ = nullptr;
  // Round-robin cursor: spreading submissions keeps the rings even without
  // any shared work queue.
  alignas(kFalseSharingPad) std::atomic<std::uint64_t> next_slot_{0};
  std::atomic<bool> stop_{false};
  std::atomic<bool> cancel_{false};
  alignas(kFalseSharingPad) std::atomic<std::uint32_t> epoch_{0};
  alignas(kFalseSharingPad) std::atomic<std::uint64_t> submitted_{0};
  alignas(kFalseSharingPad) std::atomic<std::uint64_t> outstanding_{0};
  alignas(kFalseSharingPad) std::atomic<std::uint64_t> completed_{0};
  std::thread* workers_ = nullptr;
};

// Process-wide pool, created on first use with default_thread_count() workers.
// Generation and the CLI reuse it; the Swift app gets it for free.
ThreadPool& shared_pool();

// A pool with at most `threads` workers (0 = the shared pool). Used where a
// caller asks for fewer lanes than the machine has, so `--threads 2` really
// means two workers and not "two lanes inside an eight-worker pool". Pools for
// small counts are cached for the process, so repeated generations do not pay
// thread creation twice.
ThreadPool& pool_for(std::uint32_t threads);

}  // namespace xylovane
