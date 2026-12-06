// Work-stealing pool: implementation.
//
// The per-worker rings are Vyukov's bounded MPMC queue (the "bounded MPMC
// queue" from 1024cores.net). Each slot carries a sequence number:
//
//   push   claim position `head` with a CAS, write the job, publish the slot
//          with sequence = position + 1. A consumer only sees the job after
//          that release store.
//   take   claim position `tail` with a CAS, read the job, then publish the
//          slot for reuse with sequence = position + capacity.
//
// `head` and `tail` are monotonically increasing 64-bit counters, never
// wrapped; `slot = counter & (capacity - 1)`. Capacity is a power of two
// (asserted below), so the masked index and the counter agree exactly.
//
// The rest of the file is about sleeping and waking workers without burning a
// core, and about keeping the outstanding-work counter exact so wait_idle()
// cannot return early.
#include "xylovane/thread_pool.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace xylovane {
namespace {

static_assert((ThreadPool::kQueueCapacity & (ThreadPool::kQueueCapacity - 1)) == 0,
              "the ring needs a power-of-two capacity");

thread_local std::uint32_t t_worker_index = kNotAPoolWorker;

// Spin rounds before parking. 200 rounds of `yield` is roughly 20-40 us on an
// M-series core: long enough to absorb a burst of chunk submissions without a
// futex round trip, short enough that an idle app costs nothing.
constexpr std::uint32_t kSpinRounds = 200;

}  // namespace

// ---------------------------------------------------------- work ring ------
ThreadPool::WorkRing::WorkRing() noexcept {
  // Slot i starts free for position i: sequence == index means "empty, ready
  // for the producer of position i".
  for (std::size_t i = 0; i < kQueueCapacity; ++i) {
    slots_[i].sequence.store(i, std::memory_order_relaxed);
  }
}

bool ThreadPool::WorkRing::push(Job job) noexcept {
  constexpr std::uint64_t mask = kQueueCapacity - 1;
  std::uint64_t position = head_.load(std::memory_order_relaxed);
  for (;;) {
    Cell& cell = slots_[position & mask];
    const std::uint64_t sequence = cell.sequence.load(std::memory_order_acquire);
    const auto difference =
        static_cast<std::int64_t>(sequence) - static_cast<std::int64_t>(position);
    if (difference == 0) {
      // Slot is free and waiting for exactly this position.
      if (head_.compare_exchange_weak(position, position + 1,
                                      std::memory_order_relaxed,
                                      std::memory_order_relaxed)) {
        cell.job = job;
        cell.sequence.store(position + 1, std::memory_order_release);
        return true;
      }
      // The CAS reloaded `position`; retry with the new one.
    } else if (difference < 0) {
      return false;  // full: the consumer is a full lap behind
    } else {
      position = head_.load(std::memory_order_relaxed);  // another producer won
    }
  }
}

bool ThreadPool::WorkRing::pop(Job& out) noexcept { return take(out); }

bool ThreadPool::WorkRing::steal(Job& out) noexcept { return take(out); }

bool ThreadPool::WorkRing::take(Job& out) noexcept {
  constexpr std::uint64_t mask = kQueueCapacity - 1;
  std::uint64_t position = tail_.load(std::memory_order_relaxed);
  for (;;) {
    Cell& cell = slots_[position & mask];
    const std::uint64_t sequence = cell.sequence.load(std::memory_order_acquire);
    const auto difference = static_cast<std::int64_t>(sequence) -
                            static_cast<std::int64_t>(position + 1);
    if (difference == 0) {
      // Slot holds the job for this position.
      if (tail_.compare_exchange_weak(position, position + 1,
                                      std::memory_order_relaxed,
                                      std::memory_order_relaxed)) {
        out = cell.job;
        // Publish the slot for the producer one lap later.
        cell.sequence.store(position + kQueueCapacity, std::memory_order_release);
        return true;
      }
    } else if (difference < 0) {
      return false;  // empty: the producer has not published this slot yet
    } else {
      position = tail_.load(std::memory_order_relaxed);  // another consumer won
    }
  }
}

// -------------------------------------------------------------- pool -------
ThreadPool::ThreadPool(std::uint32_t threads) {
  count_ = threads == 0 ? default_thread_count() : threads;
  rings_ = new WorkRing[count_];
  workers_ = new std::thread[count_];
  for (std::uint32_t i = 0; i < count_; ++i) {
    workers_[i] = std::thread([this, i]() { worker_main(i); });
  }
}

ThreadPool::~ThreadPool() {
  stop_.store(true, std::memory_order_release);
  notify_workers();
  for (std::uint32_t i = 0; i < count_; ++i) {
    if (workers_[i].joinable()) workers_[i].join();
  }
  delete[] workers_;
  delete[] rings_;
}

std::uint32_t ThreadPool::default_thread_count() noexcept {
  const unsigned n = std::thread::hardware_concurrency();
  // Never hand back 0: a pool of zero workers would make every wait hang.
  return n == 0 ? 1u : static_cast<std::uint32_t>(n);
}

std::uint32_t ThreadPool::worker_index() noexcept { return t_worker_index; }

void ThreadPool::notify_workers() noexcept {
  // fetch_add + notify_all is the futex wake pattern: a worker that loaded the
  // old epoch either sees the new one on its next check or is woken now.
  epoch_.fetch_add(1, std::memory_order_release);
  epoch_.notify_all();
}

bool ThreadPool::submit(JobFn fn, void* arg) noexcept {
  if (fn == nullptr) return false;
  if (cancel_.load(std::memory_order_acquire)) return false;

  submitted_.fetch_add(1, std::memory_order_relaxed);
  outstanding_.fetch_add(1, std::memory_order_acq_rel);

  const Job job{fn, arg};
  const std::uint64_t first =
      next_slot_.fetch_add(1, std::memory_order_relaxed) % count_;
  for (std::uint32_t i = 0; i < count_; ++i) {
    if (rings_[(first + i) % count_].push(job)) {
      // Push first, then wake: a worker that missed the wake would otherwise
      // park with the job already queued.
      notify_workers();
      return true;
    }
  }

  // Every ring is full. Running the job on the caller keeps the pool live and
  // deadlock-free rather than dropping work; the ring sizes make this path
  // unreachable for every user in this repository.
  if (!cancel_.load(std::memory_order_acquire)) fn(arg);
  complete_one();
  return true;
}

// One job retired. `notify_all` only when the counter reaches zero keeps the
// futex syscall on the tail end of a batch instead of on every job.
void ThreadPool::complete_one() noexcept {
  completed_.fetch_add(1, std::memory_order_release);
  if (outstanding_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    outstanding_.notify_all();
  }
}

void ThreadPool::wait_idle() noexcept {
  std::uint64_t outstanding = outstanding_.load(std::memory_order_acquire);
  while (outstanding != 0) {
    outstanding_.wait(outstanding, std::memory_order_acquire);
    outstanding = outstanding_.load(std::memory_order_acquire);
  }
}

void ThreadPool::request_cancel() noexcept {
  cancel_.store(true, std::memory_order_release);
  // A parked worker has nothing to drain; wake it so the queue is emptied (and
  // the outstanding counter reaches zero) even if it went to sleep first.
  notify_workers();
}

void ThreadPool::clear_cancel() noexcept {
  cancel_.store(false, std::memory_order_release);
}

bool ThreadPool::try_run_one(std::uint32_t self) noexcept {
  Job job{};
  if (rings_[self].pop(job)) {
    if (!cancel_.load(std::memory_order_acquire)) job.fn(job.arg);
    complete_one();
    return true;
  }
  if (count_ == 1) return false;

  // Steal from another worker's ring. The rotation is deterministic so a run
  // is reproducible in which jobs exist, and it finds a victim quickly instead
  // of probing the same busy ring first every time.
  const std::uint32_t start = (self + 1) % count_;
  for (std::uint32_t i = 0; i < count_ - 1; ++i) {
    const std::uint32_t victim = (start + i) % count_;
    if (rings_[victim].steal(job)) {
      if (!cancel_.load(std::memory_order_acquire)) job.fn(job.arg);
      complete_one();
      return true;
    }
  }
  return false;
}

void ThreadPool::worker_main(std::uint32_t index) noexcept {
  t_worker_index = index;
  std::uint32_t spins = 0;

  while (!stop_.load(std::memory_order_acquire)) {
    if (try_run_one(index)) {
      spins = 0;
      continue;
    }
    if (spins < kSpinRounds) {
      ++spins;
      // `yield` is enough here: the work is microseconds away (a chunk of a
      // generation or a strategy run), and a full futex park costs more than
      // a few hundred yields.
      std::this_thread::yield();
      continue;
    }
    // Park. Load the epoch *before* the final check so a submission that
    // lands in between changes the value we wait on.
    const std::uint32_t epoch = epoch_.load(std::memory_order_acquire);
    if (try_run_one(index)) {
      spins = 0;
      continue;
    }
    epoch_.wait(epoch, std::memory_order_acquire);
    spins = 0;
  }

  // Shutdown: drain whatever is queued so no outstanding counter is left set.
  while (try_run_one(index)) {
  }
}

ThreadPool& shared_pool() {
  // Function-local static: constructed on first use, destroyed at exit after
  // every other static that might still submit. Initialisation is thread-safe
  // in C++11 and later.
  static ThreadPool pool;
  return pool;
}

ThreadPool& pool_for(std::uint32_t threads) {
  if (threads == 0 || threads >= shared_pool().size()) return shared_pool();
  // One cached pool per requested lane count. The set is tiny (at most
  // hardware_concurrency entries), and creating it happens at most once per
  // count for the life of the process.
  static std::mutex mutex;
  static std::map<std::uint32_t, std::unique_ptr<ThreadPool>> pools;
  const std::lock_guard<std::mutex> lock(mutex);
  auto& slot = pools[threads];
  if (!slot) slot = std::make_unique<ThreadPool>(threads);
  return *slot;
}

}  // namespace xylovane
