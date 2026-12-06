// Synthetic market data generation.
//
// Purpose: produce multi-gigabyte bar and tick datasets fast enough to feed the
// engine during development, deterministically, so a benchmark run on a laptop
// is reproducible bit for bit.
//
// Design:
//   * the output file is mapped writable and generated in place - no staging
//     buffers, no second copy, the SSD eventually sees exactly the bytes that
//     are already in the page cache;
//   * the row range is split into fixed-size chunks; each chunk has its own RNG
//     seeded from (run seed, chunk index), so results do not depend on how many
//     threads ran;
//   * price paths are generated per chunk in relative log space, then a cheap
//     prefix pass over chunk deltas gives each chunk its absolute price level,
//     which is applied in a second parallel pass. That keeps chunks
//     independent (parallel) and the path continuous (correct) at once.
#include "xylovane/synthetic.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <thread>
#include <vector>

#include "xylovane/data_store.hpp"
#include "xylovane/records.hpp"
#include "xylovane/rng.hpp"

namespace xylovane {
namespace {

using Clock = std::chrono::steady_clock;

// Trading-year length in nanoseconds: 252 sessions of 6.5 hours.
constexpr double kYearNs = 252.0 * 6.5 * 3600.0 * 1e9;

std::uint32_t hardware_threads() noexcept {
  const unsigned n = std::thread::hardware_concurrency();
  return n == 0 ? 1u : static_cast<std::uint32_t>(n);
}

// Runs `fn(chunk)` for every chunk index. The calling thread participates, so
// a single-threaded host never pays for thread creation. Phase 5 replaces this
// dispatcher with the core-pinned work-stealing pool.
void parallel_chunks(std::uint32_t chunks, std::uint32_t threads,
                     const std::function<void(std::uint32_t)>& fn) {
  if (chunks == 0) return;
  if (threads <= 1 || chunks == 1) {
    for (std::uint32_t c = 0; c < chunks; ++c) fn(c);
    return;
  }
  std::atomic<std::uint32_t> next{0};
  const auto worker = [&]() {
    for (;;) {
      const std::uint32_t c = next.fetch_add(1, std::memory_order_relaxed);
      if (c >= chunks) return;
      fn(c);
    }
  };
  const std::uint32_t helpers = std::min<std::uint32_t>(threads, chunks) - 1;
  std::vector<std::thread> pool;
  pool.reserve(helpers);
  for (std::uint32_t t = 0; t < helpers; ++t) pool.emplace_back(worker);
  worker();
  for (auto& thread : pool) thread.join();
}

// Round to the instrument's tick grid. Applied to every emitted price so the
// data has the granularity of a real book.
XYLOVANE_FORCE_INLINE double round_to_tick(double price, double tick) noexcept {
  if (tick <= 0.0) return price;
  return std::nearbyint(price / tick) * tick;
}

GenReport failure(StoreStatus status, std::string message) {
  GenReport report;
  report.status = status;
  report.message = std::move(message);
  return report;
}

}  // namespace

std::uint32_t resolve_thread_count(std::uint32_t requested) noexcept {
  return requested == 0 ? hardware_threads() : requested;
}

GenReport generate_bars(std::string_view path, std::uint64_t rows,
                        const SyntheticBarsParams& params, AtomicProgress* progress,
                        bool compute_checksums) {
  if (rows == 0) return failure(StoreStatus::invalid_schema, "row count must be positive");
  if (!(params.annual_vol > 0.0) || !(params.start_price > 0.0)) {
    return failure(StoreStatus::invalid_schema, "start_price and annual_vol must be positive");
  }

  const auto started = Clock::now();
  const std::uint32_t threads = resolve_thread_count(params.threads);
  const std::uint64_t chunk_rows =
      std::max<std::uint64_t>(params.rows_per_chunk, 4096);
  const std::uint32_t chunks = static_cast<std::uint32_t>((rows + chunk_rows - 1) / chunk_rows);

  DatasetSchema schema(rows);
  schema.add_all(std::span<const ColumnSpec>(kBarSchema));

  WriterResult created = DatasetFileWriter::create(path, schema, compute_checksums);
  if (!created.ok()) return failure(created.status, created.message);

  DatasetFileWriter& writer = *created.writer;
  std::span<std::int64_t> ts = writer.column<std::int64_t>("ts_ns");
  std::span<double> open = writer.column<double>("open");
  std::span<double> high = writer.column<double>("high");
  std::span<double> low = writer.column<double>("low");
  std::span<double> close = writer.column<double>("close");
  std::span<double> volume = writer.column<double>("volume");
  if (ts.empty() || open.empty() || high.empty() || low.empty() || close.empty() ||
      volume.empty()) {
    return failure(StoreStatus::invalid_schema, "bar schema could not be materialised");
  }

  if (progress != nullptr) {
    progress->store(0, std::memory_order_relaxed);
  }

  const double dt_bar = static_cast<double>(params.bar_interval_ns) / kYearNs;
  const std::uint32_t substeps = std::max<std::uint32_t>(params.substeps, 1);
  const double dt = dt_bar / static_cast<double>(substeps);
  const double sqrt_dt = std::sqrt(dt);

  std::vector<double> chunk_end_log(chunks, 0.0);

  // Pass 1: relative log-path per chunk, plus everything that needs no offset.
  parallel_chunks(chunks, threads, [&](std::uint32_t c) {
    const std::uint64_t i0 = static_cast<std::uint64_t>(c) * chunk_rows;
    const std::uint64_t i1 = std::min<std::uint64_t>(rows, i0 + chunk_rows);
    Rng rng(chunk_seed(params.seed, c));

    double sigma = params.annual_vol;
    double log_price = 0.0;

    for (std::uint64_t i = i0; i < i1; ++i) {
      const double bar_open = log_price;
      double bar_high = log_price;
      double bar_low = log_price;

      for (std::uint32_t s = 0; s < substeps; ++s) {
        sigma += params.vol_mean_reversion * (params.annual_vol - sigma) * dt +
                 params.vol_of_vol * sigma * sqrt_dt * rng.next_normal();
        if (sigma < 1e-4) sigma = 1e-4;

        log_price += (params.annual_drift - 0.5 * sigma * sigma) * dt +
                     sigma * sqrt_dt * rng.next_normal();
        bar_high = std::max(bar_high, log_price);
        bar_low = std::min(bar_low, log_price);
      }

      ts[i] = params.start_ts_ns +
              static_cast<std::int64_t>(i) * params.bar_interval_ns;
      open[i] = bar_open;
      high[i] = bar_high;
      low[i] = bar_low;
      close[i] = log_price;
      volume[i] = params.base_volume * std::exp(0.35 * rng.next_normal());
    }

    chunk_end_log[c] = log_price;
    if (progress != nullptr) {
      progress->fetch_add(i1 - i0, std::memory_order_relaxed);
    }
  });

  // Prefix over chunk deltas: chunk c starts where chunk c-1 ended.
  std::vector<double> chunk_offset(chunks, 0.0);
  {
    double accumulated = 0.0;
    for (std::uint32_t c = 0; c < chunks; ++c) {
      chunk_offset[c] = accumulated;
      accumulated += chunk_end_log[c];
    }
  }

  // Pass 2: lift relative log prices onto the absolute level and quantise.
  const double tick = params.tick_size;
  parallel_chunks(chunks, threads, [&](std::uint32_t c) {
    const std::uint64_t i0 = static_cast<std::uint64_t>(c) * chunk_rows;
    const std::uint64_t i1 = std::min<std::uint64_t>(rows, i0 + chunk_rows);
    const double scale = params.start_price * std::exp(chunk_offset[c]);
    for (std::uint64_t i = i0; i < i1; ++i) {
      open[i] = round_to_tick(scale * std::exp(open[i]), tick);
      high[i] = round_to_tick(scale * std::exp(high[i]), tick);
      low[i] = round_to_tick(scale * std::exp(low[i]), tick);
      close[i] = round_to_tick(scale * std::exp(close[i]), tick);
    }
  });

  const std::uint64_t file_bytes = writer.file_bytes();
  if (!writer.commit()) {
    return failure(StoreStatus::write_failed, writer.error());
  }

  GenReport report;
  report.ok = true;
  report.rows = rows;
  report.file_bytes = file_bytes;
  report.chunks = chunks;
  report.threads = threads;
  report.seconds = std::chrono::duration<double>(Clock::now() - started).count();
  return report;
}

GenReport generate_ticks(std::string_view path, std::uint64_t rows,
                         const SyntheticTicksParams& params, AtomicProgress* progress,
                         bool compute_checksums) {
  if (rows == 0) return failure(StoreStatus::invalid_schema, "row count must be positive");
  if (!(params.start_price > 0.0) || !(params.micro_vol > 0.0) ||
      params.ticks_per_bar == 0 || params.bar_interval_ns <= 0) {
    return failure(StoreStatus::invalid_schema, "invalid tick generation parameters");
  }

  const auto started = Clock::now();
  const std::uint32_t threads = resolve_thread_count(params.threads);
  const std::uint64_t chunk_rows = std::max<std::uint64_t>(params.rows_per_chunk, 4096);
  const std::uint32_t chunks = static_cast<std::uint32_t>((rows + chunk_rows - 1) / chunk_rows);

  DatasetSchema schema(rows);
  schema.add_all(std::span<const ColumnSpec>(kTickSchema));

  WriterResult created = DatasetFileWriter::create(path, schema, compute_checksums);
  if (!created.ok()) return failure(created.status, created.message);

  DatasetFileWriter& writer = *created.writer;
  std::span<std::int64_t> ts = writer.column<std::int64_t>("ts_ns");
  std::span<double> price = writer.column<double>("price");
  std::span<double> size = writer.column<double>("size");
  std::span<std::int8_t> side = writer.column<std::int8_t>("side");
  std::span<std::uint8_t> type = writer.column<std::uint8_t>("type");
  std::span<std::uint32_t> seq = writer.column<std::uint32_t>("seq");
  if (ts.empty() || price.empty() || size.empty() || side.empty() || type.empty() ||
      seq.empty()) {
    return failure(StoreStatus::invalid_schema, "tick schema could not be materialised");
  }

  if (progress != nullptr) progress->store(0, std::memory_order_relaxed);

  const std::int64_t gap_ns =
      std::max<std::int64_t>(1, params.bar_interval_ns / static_cast<std::int64_t>(params.ticks_per_bar));
  const double dt = static_cast<double>(gap_ns) / kYearNs;
  const double sqrt_dt = std::sqrt(dt);

  std::vector<double> chunk_end_log(chunks, 0.0);

  // Pass 1: relative log mids, timestamps, aggressor side, sizes.
  parallel_chunks(chunks, threads, [&](std::uint32_t c) {
    const std::uint64_t i0 = static_cast<std::uint64_t>(c) * chunk_rows;
    const std::uint64_t i1 = std::min<std::uint64_t>(rows, i0 + chunk_rows);
    Rng rng(chunk_seed(params.seed ^ 0x5DEECE66Dull, c));

    double log_mid = 0.0;
    for (std::uint64_t i = i0; i < i1; ++i) {
      // Ornstein-Uhlenbeck microstructure noise, mean reverting to the anchor.
      log_mid += -params.mean_reversion * log_mid * dt +
                 params.micro_vol * sqrt_dt * rng.next_normal();

      ts[i] = params.start_ts_ns + static_cast<std::int64_t>(i) * gap_ns;
      price[i] = log_mid;
      size[i] = params.base_trade_size * std::exp(0.5 * rng.next_normal());
      side[i] = (rng.next_u64() & 1u) ? std::int8_t{1} : std::int8_t{-1};
      type[i] = static_cast<std::uint8_t>((rng.next_u64() % 100u) < 88u ? 0u : 1u);
      seq[i] = static_cast<std::uint32_t>(i);
    }
    chunk_end_log[c] = log_mid;
    if (progress != nullptr) progress->fetch_add(i1 - i0, std::memory_order_relaxed);
  });

  std::vector<double> chunk_offset(chunks, 0.0);
  {
    double accumulated = 0.0;
    for (std::uint32_t c = 0; c < chunks; ++c) {
      chunk_offset[c] = accumulated;
      accumulated += chunk_end_log[c];
    }
  }

  // Pass 2: absolute price, spread crossed by the aggressor, tick quantisation.
  //
  // Chunk offsets chain, so across the whole file the anchor is a continuous
  // random walk (sd grows as sqrt(chunks)) while inside each chunk the mid
  // mean-reverts to that anchor. That is the intended price process for the
  // tick dataset: a drifting instrument with stationary microstructure, not a
  // pinned constant. Callers that need a tighter band should shorten the file
  // or lower micro_vol / raise mean_reversion.
  const double half_spread = params.spread_bps * 1e-4 * 0.5;
  const double tick = params.tick_size;
  parallel_chunks(chunks, threads, [&](std::uint32_t c) {
    const std::uint64_t i0 = static_cast<std::uint64_t>(c) * chunk_rows;
    const std::uint64_t i1 = std::min<std::uint64_t>(rows, i0 + chunk_rows);
    const double anchor = params.start_price * std::exp(chunk_offset[c]);
    for (std::uint64_t i = i0; i < i1; ++i) {
      const double mid = anchor * std::exp(price[i]);
      price[i] = round_to_tick(mid * (1.0 + half_spread * static_cast<double>(side[i])), tick);
      if (type[i] == 1) size[i] *= params.quote_size_multiplier;
    }
  });

  const std::uint64_t file_bytes = writer.file_bytes();
  if (!writer.commit()) {
    return failure(StoreStatus::write_failed, writer.error());
  }

  GenReport report;
  report.ok = true;
  report.rows = rows;
  report.file_bytes = file_bytes;
  report.chunks = chunks;
  report.threads = threads;
  report.seconds = std::chrono::duration<double>(Clock::now() - started).count();
  return report;
}

}  // namespace xylovane
