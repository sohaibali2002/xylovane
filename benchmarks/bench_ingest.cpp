// CLI judge for the storage and generation layer.
//
//   xylovane_cli gen bars  <path> <rows> [--threads N] [--seed N]
//   xylovane_cli gen ticks <path> <rows> [--threads N] [--seed N]
//   xylovane_cli info <path>
//   xylovane_cli scan <path> [--verify]
//   xylovane_cli bench [--bars N] [--ticks N] [--dir PATH] [--threads N]
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "xylovane/crc32c.hpp"
#include "xylovane/data_store.hpp"
#include "xylovane/platform.hpp"
#include "xylovane/records.hpp"
#include "xylovane/synthetic.hpp"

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
               "xylovane_cli - storage and generation judge\n"
               "  gen bars  <path> <rows> [--threads N] [--seed N]\n"
               "  gen ticks <path> <rows> [--threads N] [--seed N]\n"
               "  info <path>\n"
               "  scan <path> [--verify]\n"
               "  bench [--bars N] [--ticks N] [--dir PATH] [--threads N]\n");
  return 2;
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
  for (int i = 5; i + 1 < argc; i += 2) {
    if (std::strcmp(argv[i], "--threads") == 0) threads = static_cast<std::uint32_t>(parse_u64(argv[i + 1], 0));
    if (std::strcmp(argv[i], "--seed") == 0) { seed = parse_u64(argv[i + 1], 0); seed_set = true; }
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
  return usage();
}
