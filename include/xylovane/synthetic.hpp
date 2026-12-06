// Synthetic bar / tick dataset generation.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

#include "xylovane/binary_format.hpp"

namespace xylovane {

// Counts rows written so far; polled by the SwiftUI progress bar on its own
// thread while generation runs. Relaxed ordering is enough: it is a counter.
using AtomicProgress = std::atomic<std::uint64_t>;

struct SyntheticBarsParams {
  double start_price = 100.0;
  double annual_drift = 0.08;
  double annual_vol = 0.22;
  // OU volatility state: half-life 1/vol_mean_reversion years, stationary sd
  // of vol_of_vol * annual_vol / sqrt(2 * vol_mean_reversion) ≈ 5.5 vol points.
  double vol_of_vol = 0.7;
  double vol_mean_reversion = 4.0;
  double base_volume = 1200.0;
  double tick_size = 0.01;
  std::int64_t start_ts_ns = 1'700'000'000'000'000'000LL;
  std::int64_t bar_interval_ns = 60'000'000'000LL;  // 1 minute
  std::uint32_t substeps = 4;                        // intrabar path resolution
  std::uint64_t seed = 0x9E3779B97F4A7C15ull;
  std::uint32_t threads = 0;                         // 0 = hardware concurrency
  std::uint32_t rows_per_chunk = 1u << 20;
};

struct SyntheticTicksParams {
  double start_price = 100.0;
  double micro_vol = 2.0;        // annualised microstructure volatility
  double mean_reversion = 40.0;  // pull back to the anchor, per year
  double spread_bps = 1.5;
  double base_trade_size = 100.0;
  // Resting size on a quote tick is this many times a single print: one trade
  // must not empty the visible level, or every taker order would be rejected
  // against a book the feed never refills.
  double quote_size_multiplier = 10.0;
  double tick_size = 0.01;
  std::int64_t start_ts_ns = 1'700'000'000'000'000'000LL;
  std::int64_t bar_interval_ns = 60'000'000'000LL;
  std::uint32_t ticks_per_bar = 8;
  std::uint64_t seed = 0x51ED270B3A9C0FF1ull;
  std::uint32_t threads = 0;
  std::uint32_t rows_per_chunk = 1u << 20;
};

struct GenReport {
  bool ok = false;
  StoreStatus status = StoreStatus::ok;
  std::string message;
  double seconds = 0.0;
  std::uint64_t rows = 0;
  std::uint64_t file_bytes = 0;
  std::uint32_t chunks = 0;
  std::uint32_t threads = 0;

  [[nodiscard]] double rows_per_second() const noexcept {
    return seconds > 0.0 ? static_cast<double>(rows) / seconds : 0.0;
  }
};

// Writes a bars dataset to `path`. The file appears atomically on success.
// `progress` (optional) is set to the row count as chunks complete.
GenReport generate_bars(std::string_view path, std::uint64_t rows,
                        const SyntheticBarsParams& params = {},
                        AtomicProgress* progress = nullptr,
                        bool compute_checksums = true);

GenReport generate_ticks(std::string_view path, std::uint64_t rows,
                         const SyntheticTicksParams& params = {},
                         AtomicProgress* progress = nullptr,
                         bool compute_checksums = true);

std::uint32_t resolve_thread_count(std::uint32_t requested) noexcept;

}  // namespace xylovane
