// CLI judge for the storage, generation and execution layers.
//
//   xylovane_cli gen bars  <path> <rows> [--threads N] [--seed N]
//   xylovane_cli gen ticks <path> <rows> [--threads N] [--seed N]
//   xylovane_cli info <path>
//   xylovane_cli scan <path> [--verify]
//   xylovane_cli bench [--bars N] [--ticks N] [--dir PATH] [--threads N]
//   xylovane_cli backtest <path> [--strategy ema_cross|mean_reversion]
//                              [--feed-latency-us N] [--order-latency-us N]
//                              [--jitter-us N] [--slippage-bps F]
//                              [--taker-fee-bps F] [--maker-fee-bps F]
//                              [--cash F] [--seed N]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "xylovane/crc32c.hpp"
#include "xylovane/data_store.hpp"
#include "xylovane/engine.hpp"
#include "xylovane/platform.hpp"
#include "xylovane/records.hpp"
#include "xylovane/strategies.hpp"
#include "xylovane/strategy_ast.hpp"
#include "xylovane/sweep.hpp"
#include "xylovane/synthetic.hpp"
#include "xylovane/thread_pool.hpp"
#include "xylovane/validation.hpp"

namespace {

using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

void human_bytes(double bytes, char* out, std::size_t capacity) {
  const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  int unit = 0;
  while (bytes >= 1024.0 && unit < 4) {
    bytes /= 1024.0;
    ++unit;
  }
  std::snprintf(out, capacity, "%.2f %s", bytes, units[unit]);
}

void print_platform() {
  std::printf("arch      : %s%s\n",
#if XYLOVANE_APPLE_SILICON
              "arm64 (Apple Silicon)",
#elif XYLOVANE_ARCH_ARM64
              "arm64",
#elif XYLOVANE_ARCH_X86_64
              "x86_64",
#else
              "unknown",
#endif
#if XYLOVANE_HAS_NEON
              " · NEON"
#else
              " · portable fallback"
#endif
  );
  std::printf("cache line: %zu bytes\n", xylovane::kCacheLineSize);
}

std::uint64_t parse_u64(const char* text, std::uint64_t fallback) {
  if (text == nullptr) return fallback;
  char* end = nullptr;
  const unsigned long long value = std::strtoull(text, &end, 10);
  if (end == text) return fallback;
  return static_cast<std::uint64_t>(value);
}

double percentile(const std::vector<std::uint64_t>& samples, double q) {
  if (samples.empty()) return 0.0;
  std::vector<std::uint64_t> sorted = samples;
  std::sort(sorted.begin(), sorted.end());
  std::size_t index = static_cast<std::size_t>(q * static_cast<double>(sorted.size() - 1));
  return static_cast<double>(sorted[index]);
}

struct ScanReport {
  bool ok = false;
  double seconds = 0.0;
  double bytes = 0.0;
  double rows_per_second = 0.0;
  double p50_block_ms = 0.0;
  double p99_block_ms = 0.0;
  double p999_block_ms = 0.0;
  double ns_per_row = 0.0;
  bool checksums_ok = false;
  double price_first = 0.0;
  double price_last = 0.0;
  double price_min = 0.0;
  double price_max = 0.0;
  double price_mean = 0.0;
};

int usage() {
  std::fprintf(stderr,
               "xylovane_cli - storage, generation and execution judge\n"
               "  gen bars  <path> <rows> [--threads N] [--seed N]\n"
               "  gen ticks <path> <rows> [--threads N] [--seed N]\n"
               "            [--ticks-per-bar N] [--bar-seconds F]\n"
               "  info <path>\n"
               "  scan <path> [--verify]\n"
               "  bench [--bars N] [--ticks N] [--dir PATH] [--threads N]\n"
               "  backtest <path> [--strategy ema_cross|mean_reversion]\n"
               "                  [--feed-latency-us N] [--order-latency-us N]\n"
               "                  [--jitter-us N] [--slippage-bps F]\n"
               "                  [--taker-fee-bps F] [--maker-fee-bps F]\n"
               "                  [--cash F] [--seed N]\n"
               "  sweep <path> [--fast A:B:S] [--slow A:B:S] [--alloc F]\n"
               "               [--threads N] [--long-only] [--trials N]\n"
               "               [--mc-paths N] [--top N] [--cash F] [--seed N]\n"
               "               [--indicator-cache] [--compare-cache]\n"
               "  walk-forward <path> --train ROWS [--holdout ROWS] [--step ROWS]\n"
               "               [--fast A:B:S] [--slow A:B:S] [--threads N]\n"
               "               [--long-only] [--slippage-bps F]\n");
  return 2;
}

double parse_double(const char* text, double fallback) {
  if (text == nullptr) return fallback;
  char* end = nullptr;
  const double value = std::strtod(text, &end);
  return end == text ? fallback : value;
}

std::int64_t micros_to_ns(double micros) {
  return static_cast<std::int64_t>(micros * 1000.0);
}

double ns_to_micros(double ns) { return ns / 1000.0; }

// Runs one strategy over one dataset and prints the report the README quotes.
// Every number comes from the same library the tests exercise; the CLI adds no
// arithmetic of its own beyond unit conversion.
int cmd_backtest(int argc, char** argv) {
  if (argc < 3) return usage();
  const std::string path = argv[2];

  std::string strategy_name = "auto";
  xylovane::ExecutionConfig config;
  double feed_us = 20.0;
  double order_us = 50.0;
  double jitter_us = 0.0;
  double initial_cash = 1'000'000.0;

  for (int i = 3; i + 1 < argc; i += 2) {
    const char* flag = argv[i];
    const char* value = argv[i + 1];
    if (std::strcmp(flag, "--strategy") == 0) {
      strategy_name = value;
    } else if (std::strcmp(flag, "--feed-latency-us") == 0) {
      feed_us = parse_double(value, feed_us);
    } else if (std::strcmp(flag, "--order-latency-us") == 0) {
      order_us = parse_double(value, order_us);
    } else if (std::strcmp(flag, "--jitter-us") == 0) {
      jitter_us = parse_double(value, jitter_us);
    } else if (std::strcmp(flag, "--slippage-bps") == 0) {
      config.slippage_bps = parse_double(value, config.slippage_bps);
    } else if (std::strcmp(flag, "--taker-fee-bps") == 0) {
      config.taker_fee_bps = parse_double(value, config.taker_fee_bps);
    } else if (std::strcmp(flag, "--maker-fee-bps") == 0) {
      config.maker_fee_bps = parse_double(value, config.maker_fee_bps);
    } else if (std::strcmp(flag, "--cash") == 0) {
      initial_cash = parse_double(value, initial_cash);
    } else if (std::strcmp(flag, "--seed") == 0) {
      config.latency_seed = parse_u64(value, config.latency_seed);
    } else {
      std::fprintf(stderr, "backtest: unknown option %s\n", flag);
      return 2;
    }
  }

  config.feed_latency_ns = micros_to_ns(feed_us);
  config.order_latency_ns = micros_to_ns(order_us);
  config.latency_jitter_ns = micros_to_ns(jitter_us);
  config.portfolio.initial_cash = initial_cash;
  if (config.feed_latency_ns < 0 || config.order_latency_ns < 0 ||
      config.latency_jitter_ns < 0 || !(initial_cash > 0.0)) {
    std::fprintf(stderr, "backtest: latencies and cash must be non-negative\n");
    return 2;
  }

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  if (!opened.ok()) {
    std::fprintf(stderr, "backtest: cannot open %s: %s (%s)\n", path.c_str(),
                 xylovane::status_message(opened.status), opened.message.c_str());
    return 1;
  }
  const xylovane::MappedDataset& dataset = *opened.dataset;

  // Bars carry a close column (the fourth price-role column); ticks do not.
  // The mode decides the column layout, so it is derived from the schema
  // rather than guessed.
  const bool bars = dataset.find_role(xylovane::ColumnRole::price, 3) >= 0;
  if (!bars && dataset.find_role(xylovane::ColumnRole::price, 0) < 0) {
    std::fprintf(stderr, "backtest: %s has no price column\n", path.c_str());
    return 1;
  }
  if (strategy_name == "auto") {
    strategy_name = bars ? "ema_cross" : "mean_reversion";
  } else if (strategy_name != "ema_cross" && strategy_name != "mean_reversion") {
    std::fprintf(stderr, "backtest: unknown strategy %s\n", strategy_name.c_str());
    return 2;
  }
  if (bars != (strategy_name == "ema_cross")) {
    std::fprintf(stderr,
                 "backtest: strategy %s does not match a %s dataset "
                 "(use --strategy %s)\n",
                 strategy_name.c_str(), bars ? "bar" : "tick",
                 bars ? "ema_cross" : "mean_reversion");
    return 1;
  }

  xylovane::BacktestResult result;
  if (bars) {
    xylovane::EmaCrossStrategy strategy;
    result = xylovane::run_bars(dataset, strategy, config);
  } else {
    xylovane::MeanReversionStrategy strategy;
    result = xylovane::run_ticks(dataset, strategy, config);
  }

  const xylovane::Metrics& m = result.metrics;
  std::printf("dataset   : %s (%s, %" PRIu64 " events)\n", path.c_str(),
              bars ? "bars" : "ticks", result.events);
  std::printf("strategy  : %s\n", strategy_name.c_str());
  std::printf("engine    : feed %.1f us, order %.1f us, jitter %.1f us\n",
              ns_to_micros(static_cast<double>(config.feed_latency_ns)),
              ns_to_micros(static_cast<double>(config.order_latency_ns)),
              ns_to_micros(static_cast<double>(config.latency_jitter_ns)));
  std::printf("execution : slippage %.2f bps, taker fee %.2f bps, maker fee %.2f bps\n",
              config.slippage_bps, config.taker_fee_bps, config.maker_fee_bps);
  std::printf("throughput: %.0f events/s in %.3f s\n", result.events_per_second,
              result.wall_seconds);
  std::printf("orders    : %" PRIu64 " submitted, %" PRIu64 " filled, %" PRIu64
              " rejected, %" PRIu64 " cancelled\n",
              result.orders_submitted, result.orders_filled, result.orders_rejected,
              result.orders_cancelled);
  std::printf("fills     : %" PRIu64 " (%" PRIu64 " left a remainder)\n", result.fills,
              result.partial_fills);
  std::printf("latency   : p50 %.1f us, p99 %.1f us, p99.9 %.1f us, max %.1f us (%" PRIu64
              " samples)\n",
              ns_to_micros(result.latency.p50_ns), ns_to_micros(result.latency.p99_ns),
              ns_to_micros(result.latency.p999_ns), ns_to_micros(result.latency.max_ns),
              result.latency.samples);
  std::printf("equity    : %.2f -> %.2f (%.3f %%)\n", result.initial_equity,
              result.final_equity, m.total_return * 100.0);
  std::printf("ledger    : realized %.2f, unrealized %.2f, fees %.2f, position %.6f\n",
              m.realized_pnl,
              result.final_position * (result.last_price - result.final_average_cost),
              result.fees_paid, result.final_position);
  if (m.annualised) {
    std::printf("risk      : CAGR %.3f %%, vol %.3f %%, Sharpe %.3f, Sortino %.3f\n",
                m.cagr * 100.0, m.annualized_volatility * 100.0, m.sharpe, m.sortino);
    std::printf("drawdown  : %.3f %% (Calmar %.3f)\n", m.max_drawdown * 100.0, m.calmar);
  } else {
    std::printf("risk      : n/a (run spans %.3f h, under a day; annualising would "
                "invent information)\n",
                m.years * 365.0 * 24.0);
    std::printf("drawdown  : %.3f %%\n", m.max_drawdown * 100.0);
  }
  std::printf("trades    : %" PRIu64 " closing fills, win rate %.2f %%, profit factor %.3f\n",
              m.closing_fills, m.win_rate * 100.0, m.profit_factor);
  std::printf("invariants: %" PRIu64 " violations\n", result.invariant_violations);

  if (!result.ok()) {
    std::fprintf(stderr, "backtest failed: %s\n",
                 xylovane::run_status_message(result.status));
    return 1;
  }
  return 0;
}

// Full-column scan: CRC32C over every byte of every column (pure memory
// bandwidth), plus per-block latency on the primary price column.
ScanReport scan_dataset(const xylovane::MappedDataset& dataset, bool verify) {
  ScanReport report{};
  const auto start = Clock::now();

  std::uint64_t total_bytes = 0;
  std::uint32_t checksum = 0;
  for (std::uint32_t i = 0; i < dataset.column_count(); ++i) {
    const std::uint64_t bytes = dataset.column_bytes(i);
    total_bytes += bytes;
    checksum = xylovane::crc32c(dataset.column_data(i), static_cast<std::size_t>(bytes), checksum);
  }
  report.seconds = seconds_since(start);
  report.bytes = static_cast<double>(total_bytes);
  report.rows_per_second = report.seconds > 0.0
                               ? static_cast<double>(dataset.rows()) / report.seconds
                               : 0.0;

  if (verify) {
    report.checksums_ok = dataset.verify_checksums(nullptr);
  }

  const std::int32_t price_index = dataset.find_role(xylovane::ColumnRole::price);
  if (price_index >= 0) {
    const std::span<const double> prices = dataset.column<double>(static_cast<std::uint32_t>(price_index));
    constexpr std::size_t kBlock = 65536;
    std::vector<std::uint64_t> block_ns;
    block_ns.reserve(prices.size() / kBlock + 1);

    const auto price_start = Clock::now();
    double global_sum = 0.0;
    double global_min = prices.empty() ? 0.0 : prices[0];
    double global_max = global_min;
    for (std::size_t offset = 0; offset < prices.size(); offset += kBlock) {
      const std::size_t end = std::min(prices.size(), offset + kBlock);
      const auto block_start = Clock::now();
      double sum = 0.0;
      double lo = prices[offset];
      double hi = prices[offset];
      for (std::size_t i = offset; i < end; ++i) {
        sum += prices[i];
        lo = prices[i] < lo ? prices[i] : lo;
        hi = prices[i] > hi ? prices[i] : hi;
      }
      volatile double sink = sum + lo + hi;
      (void)sink;
      global_sum += sum;
      global_min = lo < global_min ? lo : global_min;
      global_max = hi > global_max ? hi : global_max;
      block_ns.push_back(static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - block_start).count()));
    }
    const double price_seconds = seconds_since(price_start);
    report.p50_block_ms = percentile(block_ns, 0.50) / 1e6;
    report.p99_block_ms = percentile(block_ns, 0.99) / 1e6;
    report.p999_block_ms = percentile(block_ns, 0.999) / 1e6;
    report.ns_per_row = prices.empty() ? 0.0 : (price_seconds * 1e9) / static_cast<double>(prices.size());
    if (!prices.empty()) {
      report.price_first = prices.front();
      report.price_last = prices.back();
      report.price_min = global_min;
      report.price_max = global_max;
      report.price_mean = global_sum / static_cast<double>(prices.size());
    }
  }

  std::printf("checksum  : crc32c 0x%08" PRIx32 "\n", checksum);
  report.ok = true;
  return report;
}

int cmd_gen(int argc, char** argv) {
  if (argc < 5) return usage();
  const std::string kind = argv[2];
  const std::string path = argv[3];
  const std::uint64_t rows = parse_u64(argv[4], 0);
  if (rows == 0) {
    std::fprintf(stderr, "gen: rows must be a positive number\n");
    return 2;
  }
  std::uint32_t threads = 0;
  std::uint64_t seed = 0;
  bool seed_set = false;
  std::uint64_t ticks_per_bar = 0;
  double bar_seconds = 0.0;
  for (int i = 5; i + 1 < argc; i += 2) {
    if (std::strcmp(argv[i], "--threads") == 0) threads = static_cast<std::uint32_t>(parse_u64(argv[i + 1], 0));
    if (std::strcmp(argv[i], "--seed") == 0) { seed = parse_u64(argv[i + 1], 0); seed_set = true; }
    if (std::strcmp(argv[i], "--ticks-per-bar") == 0) ticks_per_bar = parse_u64(argv[i + 1], 0);
    if (std::strcmp(argv[i], "--bar-seconds") == 0) bar_seconds = parse_double(argv[i + 1], 0.0);
  }

  xylovane::GenReport report;
  char bytes[32];
  if (kind == "bars") {
    xylovane::SyntheticBarsParams params{};
    params.threads = threads;
    if (seed_set) params.seed = seed;
    report = xylovane::generate_bars(path, rows, params);
  } else if (kind == "ticks") {
    xylovane::SyntheticTicksParams params{};
    params.threads = threads;
    if (seed_set) params.seed = seed;
    // Tick spacing is bar_interval / ticks_per_bar; the defaults (60 s / 8)
    // produce one print every 7.5 s, which is far coarser than any latency
    // model. Dense feeds use --ticks-per-bar.
    if (ticks_per_bar > 0) params.ticks_per_bar = static_cast<std::uint32_t>(ticks_per_bar);
    if (bar_seconds > 0.0) params.bar_interval_ns = micros_to_ns(bar_seconds * 1e6);
    report = xylovane::generate_ticks(path, rows, params);
  } else {
    return usage();
  }

  if (!report.ok) {
    std::fprintf(stderr, "gen failed: %s (%s)\n", xylovane::status_message(report.status),
                 report.message.c_str());
    return 1;
  }
  human_bytes(static_cast<double>(report.file_bytes), bytes, sizeof(bytes));
  std::printf("%s: %" PRIu64 " rows · %s · %u chunks · %u threads · %.3f s · %.2f M rows/s\n",
              kind.c_str(), report.rows, bytes, report.chunks, report.threads, report.seconds,
              report.rows_per_second() / 1e6);
  return 0;
}

int cmd_info(const std::string& path) {
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  if (!opened.ok()) {
    std::fprintf(stderr, "info failed: %s (%s)\n", xylovane::status_message(opened.status),
                 opened.message.c_str());
    return 1;
  }
  const xylovane::MappedDataset& dataset = *opened.dataset;
  char bytes[32];
  human_bytes(static_cast<double>(dataset.mapped_bytes()), bytes, sizeof(bytes));
  std::printf("path      : %s\n", dataset.path().c_str());
  std::printf("format    : v%u · %u columns · %" PRIu64 " rows\n", dataset.header().format_version,
              dataset.column_count(), dataset.rows());
  std::printf("mapped    : %s\n", bytes);
  for (std::uint32_t i = 0; i < dataset.column_count(); ++i) {
    const xylovane::ColumnDesc& desc = dataset.column_desc(i);
    std::printf("  [%u] %-8s %-4s %-10s offset=%" PRIu64 " stride=%" PRIu64 " crc=%s\n", i,
                desc.name, xylovane::kind_name(static_cast<xylovane::ColumnKind>(desc.kind)),
                xylovane::role_name(static_cast<xylovane::ColumnRole>(desc.role)), desc.offset, desc.stride,
                (desc.flags & xylovane::kColumnFlagDataCrc) ? "yes" : "no");
  }
  std::printf("checksums : %s\n", dataset.verify_checksums(nullptr) ? "verified" : "MISMATCH");
  return 0;
}

int cmd_scan(const std::string& path, bool verify) {
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  if (!opened.ok()) {
    std::fprintf(stderr, "scan failed: %s (%s)\n", xylovane::status_message(opened.status),
                 opened.message.c_str());
    return 1;
  }
  const xylovane::MappedDataset& dataset = *opened.dataset;

  const auto map_start = Clock::now();
  (void)dataset.advise(xylovane::MappedDataset::Advice::willneed);
  const double map_seconds = seconds_since(map_start);

  ScanReport report = scan_dataset(dataset, verify);
  char bytes[32];
  human_bytes(report.bytes, bytes, sizeof(bytes));

  std::printf("rows      : %" PRIu64 "\n", dataset.rows());
  std::printf("scan      : %s in %.3f s · %.2f GB/s · %.2f M rows/s\n", bytes, report.seconds,
              report.bytes / report.seconds / 1e9, report.rows_per_second / 1e6);
  std::printf("latency   : %.1f ns/row · block p50 %.2f ms · p99 %.2f ms · p99.9 %.2f ms\n",
              report.ns_per_row, report.p50_block_ms, report.p99_block_ms, report.p999_block_ms);
  std::printf("price     : first %.4f · last %.4f · min %.4f · max %.4f · mean %.4f\n",
              report.price_first, report.price_last, report.price_min, report.price_max,
              report.price_mean);
  if (verify) {
    std::printf("integrity : %s\n", report.checksums_ok ? "all column checksums verified" : "MISMATCH");
  }
  std::printf("map       : %.3f ms\n", map_seconds * 1e3);
  return report.checksums_ok || !verify ? 0 : 1;
}

int cmd_bench(int argc, char** argv) {
  std::uint64_t bars = 2'000'000;
  std::uint64_t ticks = 20'000'000;
  std::uint32_t threads = 0;
  std::string dir = "/tmp";
  for (int i = 2; i + 1 < argc; i += 2) {
    if (std::strcmp(argv[i], "--bars") == 0) bars = parse_u64(argv[i + 1], bars);
    else if (std::strcmp(argv[i], "--ticks") == 0) ticks = parse_u64(argv[i + 1], ticks);
    else if (std::strcmp(argv[i], "--dir") == 0) dir = argv[i + 1];
    else if (std::strcmp(argv[i], "--threads") == 0) threads = static_cast<std::uint32_t>(parse_u64(argv[i + 1], 0));
  }

  print_platform();
  const std::string bars_path = dir + "/xylovane-bench-bars.xylovane";
  const std::string ticks_path = dir + "/xylovane-bench-ticks.xylovane";

  {
    xylovane::SyntheticBarsParams params{};
    params.threads = threads;
    xylovane::GenReport report = xylovane::generate_bars(bars_path, bars, params);
    if (!report.ok) {
      std::fprintf(stderr, "bars generation failed: %s\n", report.message.c_str());
      return 1;
    }
    char size[32];
    human_bytes(static_cast<double>(report.file_bytes), size, sizeof(size));
    std::printf("\nbars  : %" PRIu64 " bars in %.3f s → %.2f M bars/s · %s · %u threads\n",
                report.rows, report.seconds, report.rows_per_second() / 1e6, size, report.threads);
  }

  {
    xylovane::SyntheticTicksParams params{};
    params.threads = threads;
    xylovane::GenReport report = xylovane::generate_ticks(ticks_path, ticks, params);
    if (!report.ok) {
      std::fprintf(stderr, "tick generation failed: %s\n", report.message.c_str());
      return 1;
    }
    char size[32];
    human_bytes(static_cast<double>(report.file_bytes), size, sizeof(size));
    std::printf("ticks : %" PRIu64 " events in %.3f s → %.2f M events/s · %s · %u threads\n",
                report.rows, report.seconds, report.rows_per_second() / 1e6, size, report.threads);
  }

  for (const std::string& path : {bars_path, ticks_path}) {
    xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
    if (!opened.ok()) {
      std::fprintf(stderr, "open failed: %s\n", opened.message.c_str());
      return 1;
    }
    const xylovane::MappedDataset& dataset = *opened.dataset;
    const auto map_start = Clock::now();
    (void)dataset.advise(xylovane::MappedDataset::Advice::willneed);
    const double map_ms = seconds_since(map_start) * 1e3;

    ScanReport report = scan_dataset(dataset, true);
    char size[32];
    human_bytes(report.bytes, size, sizeof(size));
    std::printf("\n%s\n", path.c_str());
    std::printf("  map     : %.3f ms for %" PRIu64 " rows (no parse, no copy)\n", map_ms,
                dataset.rows());
    std::printf("  scan    : %s in %.3f s → %.2f GB/s · %.2f M rows/s\n", size, report.seconds,
                report.bytes / report.seconds / 1e9, report.rows_per_second / 1e6);
    std::printf("  latency : %.1f ns/row · block p50 %.2f ms · p99 %.2f ms · p99.9 %.2f ms\n",
                report.ns_per_row, report.p50_block_ms, report.p99_block_ms, report.p999_block_ms);
    std::printf("  price   : first %.4f · last %.4f · min %.4f · max %.4f · mean %.4f\n",
                report.price_first, report.price_last, report.price_min, report.price_max,
                report.price_mean);
    std::printf("  integrity: %s\n", report.checksums_ok ? "verified" : "MISMATCH");
  }
  return 0;
}

}  // namespace

// ---------------------------------------------------------- sweeps -------
// Command line over the library's sweep and walk-forward. The CLI prints what
// the library computed and adds no statistics of its own: every Sharpe, DSR
// and percentile below comes from sweep.hpp / validation.hpp.
namespace {

bool parse_axis(const char* text, xylovane::SweepAxis& axis) {
  // "first:last:step", all positive integers.
  unsigned first = 0;
  unsigned last = 0;
  unsigned step = 0;
  if (text == nullptr || std::sscanf(text, "%u:%u:%u", &first, &last, &step) != 3) {
    return false;
  }
  if (first == 0 || last < first || step == 0) return false;
  axis.first = first;
  axis.last = last;
  axis.step = step;
  return true;
}

}  // namespace

int cmd_sweep(int argc, char** argv) {
  if (argc < 3) return usage();
  const std::string path = argv[2];

  xylovane::SweepSpec spec;
  xylovane::AstStrategyConfig strategy_config;
  bool long_only = false;
  std::uint32_t threads = 0;
  std::uint32_t trials = 0;  // 0 = the grid size
  std::uint32_t mc_paths = 1000;
  int top = 5;
  // Benchmark switch: run the same grid twice, once sharing indicator columns
  // and once computing them per combination, then compare timings and bits.
  bool compare_cache = false;

  for (int i = 3; i < argc; ++i) {
    const char* flag = argv[i];
    // Value-less switches are checked before the value guard, so a switch in
    // the last position is not mistaken for an option missing its argument.
    if (std::strcmp(flag, "--long-only") == 0) {
      long_only = true;
      continue;
    }
    if (std::strcmp(flag, "--compare-cache") == 0) {
      compare_cache = true;
      continue;
    }
    if (std::strcmp(flag, "--indicator-cache") == 0) {
      spec.cache_indicators = true;
      continue;
    }
    if (i + 1 >= argc) {
      std::fprintf(stderr, "sweep: %s needs a value\n", flag);
      return 2;
    }
    const char* value = argv[i + 1];
    if (std::strcmp(flag, "--fast") == 0) {
      if (!parse_axis(value, spec.fast)) {
        std::fprintf(stderr, "sweep: --fast wants first:last:step\n");
        return 2;
      }
      ++i;
    } else if (std::strcmp(flag, "--slow") == 0) {
      if (!parse_axis(value, spec.slow)) {
        std::fprintf(stderr, "sweep: --slow wants first:last:step\n");
        return 2;
      }
      ++i;
    } else if (std::strcmp(flag, "--alloc") == 0) {
      strategy_config.allocation = parse_double(value, strategy_config.allocation);
      ++i;
    } else if (std::strcmp(flag, "--threads") == 0) {
      threads = static_cast<std::uint32_t>(parse_u64(value, 0));
      ++i;
    } else if (std::strcmp(flag, "--trials") == 0) {
      trials = static_cast<std::uint32_t>(parse_u64(value, 0));
      ++i;
    } else if (std::strcmp(flag, "--mc-paths") == 0) {
      mc_paths = static_cast<std::uint32_t>(parse_u64(value, mc_paths));
      ++i;
    } else if (std::strcmp(flag, "--top") == 0) {
      top = static_cast<int>(parse_u64(value, 5));
      ++i;
    } else if (std::strcmp(flag, "--cash") == 0) {
      spec.execution.portfolio.initial_cash = parse_double(value, 1'000'000.0);
      ++i;
    } else if (std::strcmp(flag, "--slippage-bps") == 0) {
      spec.execution.slippage_bps = parse_double(value, 0.0);
      ++i;
    } else if (std::strcmp(flag, "--taker-fee-bps") == 0) {
      spec.execution.taker_fee_bps = parse_double(value, 0.0);
      ++i;
    } else if (std::strcmp(flag, "--seed") == 0) {
      spec.execution.latency_seed = parse_u64(value, spec.execution.latency_seed);
      ++i;
    } else {
      std::fprintf(stderr, "sweep: unknown option %s\n", flag);
      return 2;
    }
  }

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  if (!opened.ok()) {
    std::fprintf(stderr, "sweep: cannot open %s: %s (%s)\n", path.c_str(),
                 xylovane::status_message(opened.status), opened.message.c_str());
    return 1;
  }
  const xylovane::MappedDataset& dataset = *opened.dataset;

  // A bars file carries a close column (the fourth price role); a ticks file
  // does not. The mode is read from the schema, never guessed.
  spec.mode = dataset.find_role(xylovane::ColumnRole::price, 3) >= 0
                  ? xylovane::RunMode::bars
                  : xylovane::RunMode::ticks;
  spec.long_only = long_only;
  spec.strategy = strategy_config;
  // --compare-cache is an A/B, so the run it reports must be the cached one.
  if (compare_cache) spec.cache_indicators = true;

  const std::uint64_t cells = spec.fast.count() * spec.slow.count();
  if (cells == 0) {
    std::fprintf(stderr, "sweep: empty grid\n");
    return 2;
  }

  std::vector<xylovane::SweepPoint> points(static_cast<std::size_t>(cells));
  std::atomic<std::uint64_t> progress{0};
  spec.progress_done = &progress;

  xylovane::ThreadPool pool(threads);
  std::fprintf(stderr, "sweep: %llu combinations on %u threads ...\n",
               static_cast<unsigned long long>(cells), pool.size());
  const xylovane::SweepReport report =
      xylovane::run_sweep(dataset, pool, spec, points);

  std::printf("dataset    : %s (%s, %llu events)\n", path.c_str(),
              spec.mode == xylovane::RunMode::bars ? "bars" : "ticks",
              static_cast<unsigned long long>(dataset.rows()));
  std::printf("grid       : fast %u..%u step %u x slow %u..%u step %u = %llu\n",
              spec.fast.first, spec.fast.last, spec.fast.step, spec.slow.first,
              spec.slow.last, spec.slow.step,
              static_cast<unsigned long long>(cells));
  std::printf("runtime    : %llu backtested in %.2f s (%.1f runs/s)\n",
              static_cast<unsigned long long>(report.completed), report.wall_seconds,
              report.wall_seconds > 0.0
                  ? static_cast<double>(report.completed) / report.wall_seconds
                  : 0.0);
  std::printf("invariants : %llu violations\n",
              static_cast<unsigned long long>(report.invariant_violations));
  if (report.used_cache) {
    std::printf("indicators : %llu shared columns (%.1f MB, built in %.3f s)\n",
                static_cast<unsigned long long>(report.cached_series),
                static_cast<double>(report.cached_bytes) / (1024.0 * 1024.0),
                report.cache_build_seconds);
  } else {
    std::printf("indicators : computed per combination (no shared cache)\n");
  }

  if (compare_cache) {
    // Same grid, cache off. The report's wall time is the measurement; the
    // point-by-point comparison below is what proves the cache is a speed
    // change and not a results change.
    std::vector<xylovane::SweepPoint> uncached(static_cast<std::size_t>(cells));
    xylovane::SweepSpec plain_spec = spec;
    plain_spec.cache_indicators = false;
    std::atomic<std::uint64_t> plain_progress{0};
    plain_spec.progress_done = &plain_progress;
    const xylovane::SweepReport plain =
        xylovane::run_sweep(dataset, pool, plain_spec, uncached);

    bool identical = plain.completed == report.completed &&
                     plain.best == report.best;
    for (std::size_t i = 0; identical && i < uncached.size(); ++i) {
      const xylovane::Metrics& a = points[i].metrics;
      const xylovane::Metrics& b = uncached[i].metrics;
      identical = points[i].fast == uncached[i].fast &&
                  points[i].slow == uncached[i].slow &&
                  points[i].stability == uncached[i].stability &&
                  a.valid == b.valid && a.final_equity == b.final_equity &&
                  a.total_return == b.total_return && a.sharpe == b.sharpe &&
                  a.max_drawdown == b.max_drawdown && a.fills == b.fills;
    }
    const double cached_s = report.wall_seconds;
    const double plain_s = plain.wall_seconds;
    std::printf("\ncache A/B  : shared %.3f s, per-combination %.3f s, speedup %.2fx\n",
                cached_s, plain_s, cached_s > 0.0 ? plain_s / cached_s : 0.0);
    std::printf("cache A/B  : results %s\n",
                identical ? "bit-identical" : "DIFFER - cache is wrong");
    if (!identical) return 3;
  }
  if (!report.has_best) {
    std::printf("result     : no combination produced a tradeable run\n");
    return report.cancelled ? 130 : 0;
  }

  // Rank by score once, print the head of the list with stability.
  std::vector<std::uint32_t> order(static_cast<std::size_t>(cells));
  for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
  std::partial_sort(order.begin(), order.begin() + std::min<std::size_t>(top, order.size()),
                    order.end(),
                    [&points](std::uint32_t a, std::uint32_t b) {
                      return xylovane::sweep_score(points[a].metrics) >
                             xylovane::sweep_score(points[b].metrics);
                    });

  const xylovane::SweepPoint& best = points[report.best];
  const xylovane::Metrics& m = best.metrics;
  std::printf("\nbest       : fast %u slow %u\n", best.fast, best.slow);
  std::printf("  equity   : %.2f -> %.2f (%+.3f %%)\n", m.initial_equity,
              m.final_equity, m.total_return * 100.0);
  std::printf("  risk     : sharpe %.3f, sortino %.3f, max drawdown %.3f %%\n",
              m.sharpe, m.sortino, m.max_drawdown * 100.0);
  std::printf("  trades   : %llu fills, win rate %.2f %%, profit factor %.3f\n",
              static_cast<unsigned long long>(m.fills), m.win_rate * 100.0,
              m.profit_factor);
  std::printf("  stability: %.2f (neighbour support; heuristic, not a probability)\n",
              best.stability);

  // Validation of the winner. Re-running it into a kept arena is what gives the
  // curve the bootstrap needs; the sweep itself never copied a curve.
  const std::size_t arena_bytes =
      xylovane::execution_arena_bytes(dataset.rows(), spec.execution);
  xylovane::ArenaAllocator arena(arena_bytes);
  if (arena.valid()) {
    xylovane::AstProgram program = xylovane::make_ema_cross_program(
        static_cast<std::uint16_t>(best.fast),
        static_cast<std::uint16_t>(best.slow));
    xylovane::AstStrategy strategy(program, strategy_config);
    const xylovane::BacktestResult run = xylovane::run_bars_in_arena(
        dataset, strategy, spec.execution, arena);
    std::vector<double> scratch(run.equity_curve.size(), 0.0);
    xylovane::ValidationConfig validation;
    validation.monte_carlo_paths = mc_paths;
    validation.trials = trials != 0 ? trials
                                    : static_cast<std::uint32_t>(report.completed);
    const xylovane::ValidationReport vr = xylovane::validate_curve(
        run.equity_curve, run.equity_timestamps, scratch, validation);
    if (vr.valid) {
      std::printf(
          "  deflated : sharpe %.3f per sample, DSR %.3f against %u trials "
          "(expected max %.3f)\n",
          vr.sharpe_per_sample, vr.deflated_sharpe, vr.trials,
          vr.expected_max_sharpe);
      std::printf(
          "  bootstrap: max drawdown p50 %.2f %%, p95 %.2f %%, p99 %.2f %% "
          "(%u paths)\n",
          vr.drawdown_p50 * 100.0, vr.drawdown_p95 * 100.0, vr.drawdown_p99 * 100.0,
          vr.paths);
      std::printf("             terminal return p05 %.2f %%, p50 %.2f %%, p95 %.2f %%\n",
                  vr.terminal_p05 * 100.0, vr.terminal_p50 * 100.0,
                  vr.terminal_p95 * 100.0);
    } else {
      std::printf("  validation: curve too short for the analysis\n");
    }
  }

  std::printf("\ntop %d    : fast slow  sharpe  return %%  maxdd %%  stability  fills\n",
              top);
  for (std::size_t i = 0; i < std::min<std::size_t>(top, order.size()); ++i) {
    const xylovane::SweepPoint& point = points[order[i]];
    if (point.skipped || point.cancelled) continue;
    std::printf("            %4u %4u  %6.3f  %+8.3f  %7.3f  %9.2f  %5llu\n",
                point.fast, point.slow, point.metrics.sharpe,
                point.metrics.total_return * 100.0,
                point.metrics.max_drawdown * 100.0, point.stability,
                static_cast<unsigned long long>(point.metrics.fills));
  }
  if (report.cancelled) std::printf("\nsweep cancelled before the grid finished\n");
  return 0;
}

int cmd_walk_forward(int argc, char** argv) {
  if (argc < 3) return usage();
  const std::string path = argv[2];

  xylovane::WalkForwardSpec spec;
  std::uint32_t threads = 0;
  for (int i = 3; i < argc; ++i) {
    const char* flag = argv[i];
    if (std::strcmp(flag, "--long-only") == 0) {
      spec.sweep.long_only = true;
      continue;
    }
    if (i + 1 >= argc) {
      std::fprintf(stderr, "walk-forward: %s needs a value\n", flag);
      return 2;
    }
    const char* value = argv[i + 1];
    if (std::strcmp(flag, "--train") == 0) {
      spec.train_rows = parse_u64(value, 0);
    } else if (std::strcmp(flag, "--holdout") == 0) {
      spec.holdout_rows = parse_u64(value, 0);
    } else if (std::strcmp(flag, "--step") == 0) {
      spec.step_rows = parse_u64(value, 0);
    } else if (std::strcmp(flag, "--fast") == 0) {
      if (!parse_axis(value, spec.sweep.fast)) return 2;
    } else if (std::strcmp(flag, "--slow") == 0) {
      if (!parse_axis(value, spec.sweep.slow)) return 2;
    } else if (std::strcmp(flag, "--threads") == 0) {
      threads = static_cast<std::uint32_t>(parse_u64(value, 0));
    } else if (std::strcmp(flag, "--slippage-bps") == 0) {
      spec.sweep.execution.slippage_bps = parse_double(value, 0.0);
    } else if (std::strcmp(flag, "--taker-fee-bps") == 0) {
      spec.sweep.execution.taker_fee_bps = parse_double(value, 0.0);
    } else {
      std::fprintf(stderr, "walk-forward: unknown option %s\n", flag);
      return 2;
    }
    ++i;
  }
  if (spec.train_rows == 0) {
    std::fprintf(stderr, "walk-forward: --train <rows> is required\n");
    return 2;
  }

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  if (!opened.ok()) {
    std::fprintf(stderr, "walk-forward: cannot open %s: %s (%s)\n", path.c_str(),
                 xylovane::status_message(opened.status), opened.message.c_str());
    return 1;
  }
  const xylovane::MappedDataset& dataset = *opened.dataset;

  xylovane::ThreadPool pool(threads);
  const xylovane::WalkForwardReport report =
      xylovane::run_walk_forward(dataset, pool, spec);

  if (report.windows.empty()) {
    std::printf("walk-forward: dataset too short for train %llu + holdout %llu\n",
                static_cast<unsigned long long>(spec.train_rows),
                static_cast<unsigned long long>(spec.holdout_rows == 0
                                                    ? spec.step_rows == 0
                                                          ? spec.train_rows
                                                          : spec.step_rows
                                                    : spec.holdout_rows));
    return 1;
  }

  std::printf("dataset    : %s (%llu events)\n", path.c_str(),
              static_cast<unsigned long long>(dataset.rows()));
  std::printf("windows    : %zu, %llu backtests in %.2f s\n", report.windows.size(),
              static_cast<unsigned long long>(report.combinations),
              report.wall_seconds);
  std::printf("\n  train                test                 fast slow  "
              "in-sharpe  oos-return %%  oos-dd %%\n");
  for (const auto& window : report.windows) {
    std::printf("  [%6llu, %6llu)  [%6llu, %6llu)  %4u %4u  %9.3f  %+11.3f  %8.3f\n",
                static_cast<unsigned long long>(window.train_begin),
                static_cast<unsigned long long>(window.train_end),
                static_cast<unsigned long long>(window.test_begin),
                static_cast<unsigned long long>(window.test_end), window.fast,
                window.slow, window.in_sample_sharpe,
                window.out_of_sample.total_return * 100.0,
                window.out_of_sample.max_drawdown * 100.0);
  }
  std::printf("\nout-of-sample: compounded %+.3f %%, mean sharpe %.3f, "
              "%u/%zu profitable windows\n",
              report.compounded_out_of_sample * 100.0,
              report.mean_out_of_sample_sharpe, report.profitable_windows,
              report.windows.size());
  std::printf("note         : this is one path through one synthetic market "
              "model; it is not evidence of an edge\n");
  if (report.cancelled) std::printf("walk-forward cancelled early\n");
  return 0;
}

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string command = argv[1];
  if (command == "gen") return cmd_gen(argc, argv);
  if (command == "info" && argc >= 3) return cmd_info(argv[2]);
  if (command == "scan" && argc >= 3) {
    bool verify = false;
    for (int i = 3; i < argc; ++i) {
      if (std::strcmp(argv[i], "--verify") == 0) verify = true;
    }
    return cmd_scan(argv[2], verify);
  }
  if (command == "bench") return cmd_bench(argc, argv);
  if (command == "backtest") return cmd_backtest(argc, argv);
  if (command == "sweep") return cmd_sweep(argc, argv);
  if (command == "walk-forward") return cmd_walk_forward(argc, argv);
  return usage();
}
