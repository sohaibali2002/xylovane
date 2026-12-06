# Thread pool reference (`thread_pool.hpp`)

The pool that generation and sweeps share. One header, one translation unit, no
external dependency.

```cpp
#include "xylovane/thread_pool.hpp"

void work_chunk(void* state) noexcept { /* one unit of work */ }

xylovane::ThreadPool pool;              // hardware_concurrency() workers
pool.submit(&work_chunk, &state);       // job = function pointer + context
pool.wait_idle();
```

## Guarantees

| Property | What it means here |
|---|---|
| Every submitted job runs exactly once | Unless cancellation is requested, in which case queued jobs are dropped and still counted as completed. |
| `wait_idle()` returns only when everything submitted before it has finished | The completion counter is exact; a cancelled queue drains to zero instead of hanging. |
| Results are index-ordered, not completion-ordered | A sweep writes `points[combo]`; two runs with different thread counts produce identical arrays. |
| No allocation per job | Jobs are `(function pointer, void*)`. The only allocation in `parallel_for` is one vector of context records per call. |
| No CPU when idle | Workers spin for 200 `yield` rounds, then park on a futex (`std::atomic::wait`). |

## API

| Function | Contract |
|---|---|
| `ThreadPool(std::uint32_t threads = 0)` | `0` means `std::thread::hardware_concurrency()`, never below 1. |
| `bool submit(JobFn, void*)` | `JobFn` is `void(*)(void*) noexcept`. Returns false only while cancelling. Never blocks. |
| `void parallel_for(std::uint64_t chunks, F fn)` | Runs `fn(0..chunks-1)` across the pool and waits. Runs inline when called from a worker (prevents self-deadlock). |
| `void wait_idle()` | Blocks the calling thread. Must not be called from a worker. |
| `void request_cancel()` / `clear_cancel()` | Cancels queued work / re-arms the pool. |
| `submitted_jobs()`, `completed_jobs()` | Monotonic counters for diagnostics and UI progress. |
| `static worker_index()` | The worker's index, or `kNotAPoolWorker` on any other thread. |
| `shared_pool()` | Process-wide pool, created on first use. |
| `pool_for(threads)` | The shared pool, or a cached smaller pool when a caller asks for fewer lanes. |

## How work is stored

Each worker owns one bounded ring of 4096 jobs. The ring is Vyukov's MPMC queue:
a per-slot sequence number publishes a job, producers and consumers claim
positions with a CAS.

The classic Chase-Lev deque is *not* used, and that is deliberate: its push and
pop must both run on the thread that owns the deque, but in this engine every job
is submitted from outside (the CLI, the SwiftUI app). The cost of the choice is
stated plainly: the owner still drains its own ring first for cache locality, but
within a ring the order is FIFO, not the LIFO a Chase-Lev owner would get.

Cancellation does not try to unlink queued jobs from the rings. Workers pop and
discard them while the cancel flag is set, decrementing the outstanding counter
for each, so a UI polling `completed_jobs()` always reaches its total.

## What it is used for

- `synthetic.cpp`: one job per generation chunk, replacing the per-call
  `std::thread` fan-out of 0.2.
- `sweep.cpp`: one long-lived lane job per worker, each pulling combination
  indices from an atomic cursor.
- `EngineBridge.cpp`: a sweep owns a private pool so a cancel only stops that
  sweep, never an unrelated generation.

## Not verified

- No Apple Silicon measurement. The QoS hint Apple suggests for worker threads
  is not set; that needs a macOS build and a scheduler experiment.
- The pool is tested on Linux x86_64 only, under the normal, `-Werror` and
  sanitizer builds.
