// Synthetic generation: determinism, path continuity, market invariants.
#include <unistd.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>

#include "xylovane/data_store.hpp"
#include "xylovane/records.hpp"
#include "xylovane/synthetic.hpp"

#include "test_framework.hpp"

namespace {

void cleanup(const std::string& path) {
  if (!path.empty()) ::unlink(path.c_str());
}

bool same_column(const xylovane::MappedDataset& a, const xylovane::MappedDataset& b, const char* name) {
  const std::uint32_t index = static_cast<std::uint32_t>(a.find(name));
  if (index >= a.column_count() || a.column_desc(index).count != b.column_desc(index).count) {
    return false;
  }
  const std::uint64_t bytes = a.column_bytes(index);
  return std::memcmp(a.column_data(index), b.column_data(index), static_cast<std::size_t>(bytes)) == 0;
}

}  // namespace

XYLOVANE_TEST(bars_are_deterministic_across_thread_counts) {
  const std::string single = xylovane_test::temp_path("bars-1t");
  const std::string multi = xylovane_test::temp_path("bars-4t");

  xylovane::SyntheticBarsParams params{};
  params.rows_per_chunk = 8192;  // force several chunks
  params.threads = 1;
  xylovane::GenReport one = xylovane::generate_bars(single, 50'000, params);
  XYLOVANE_REQUIRE(one.ok);
  XYLOVANE_CHECK(one.chunks > 1);

  params.threads = 4;
  xylovane::GenReport many = xylovane::generate_bars(multi, 50'000, params);
  XYLOVANE_REQUIRE(many.ok);
  XYLOVANE_CHECK_EQ(many.chunks, one.chunks);

  xylovane::StoreResult a = xylovane::MappedDataset::open(single);
  xylovane::StoreResult b = xylovane::MappedDataset::open(multi);
  XYLOVANE_REQUIRE(a.ok());
  XYLOVANE_REQUIRE(b.ok());

  for (const xylovane::ColumnSpec& spec : xylovane::kBarSchema) {
    XYLOVANE_CHECK(same_column(*a.dataset, *b.dataset, std::string(spec.name).c_str()));
  }
  cleanup(single);
  cleanup(multi);
}

XYLOVANE_TEST(tick_generation_is_deterministic) {
  const std::string first = xylovane_test::temp_path("ticks-a");
  const std::string second = xylovane_test::temp_path("ticks-b");

  xylovane::SyntheticTicksParams params{};
  params.rows_per_chunk = 4096;
  XYLOVANE_REQUIRE(xylovane::generate_ticks(first, 30'000, params).ok);
  XYLOVANE_REQUIRE(xylovane::generate_ticks(second, 30'000, params).ok);

  xylovane::StoreResult a = xylovane::MappedDataset::open(first);
  xylovane::StoreResult b = xylovane::MappedDataset::open(second);
  XYLOVANE_REQUIRE(a.ok() && b.ok());
  for (const xylovane::ColumnSpec& spec : xylovane::kTickSchema) {
    XYLOVANE_CHECK(same_column(*a.dataset, *b.dataset, std::string(spec.name).c_str()));
  }
  cleanup(first);
  cleanup(second);
}

XYLOVANE_TEST(bars_respect_market_invariants) {
  const std::string path = xylovane_test::temp_path("bars-inv");
  xylovane::SyntheticBarsParams params{};
  params.rows_per_chunk = 4096;  // exercise chunk boundaries
  params.threads = 3;
  constexpr std::uint64_t rows = 40'000;
  XYLOVANE_REQUIRE(xylovane::generate_bars(path, rows, params).ok);

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  const xylovane::MappedDataset& dataset = *opened.dataset;

  const auto ts = dataset.column<std::int64_t>("ts_ns");
  const auto open = dataset.column<double>("open");
  const auto high = dataset.column<double>("high");
  const auto low = dataset.column<double>("low");
  const auto close = dataset.column<double>("close");
  const auto volume = dataset.column<double>("volume");
  XYLOVANE_REQUIRE(ts.size() == rows && close.size() == rows);

  int continuity_breaks = 0;
  int ordering_violations = 0;
  int timestamp_breaks = 0;
  for (std::uint64_t i = 0; i < rows; ++i) {
    if (!(low[i] <= open[i] && low[i] <= close[i] && high[i] >= open[i] && high[i] >= close[i])) {
      ++ordering_violations;
    }
    if (!(high[i] >= low[i]) || !(close[i] > 0.0) || !(volume[i] > 0.0)) ++ordering_violations;
    if (i > 0) {
      // Chunk boundaries included: the path is continuous everywhere.
      if (std::fabs(open[i] - close[i - 1]) > 1e-9) ++continuity_breaks;
      if (ts[i] - ts[i - 1] != params.bar_interval_ns) ++timestamp_breaks;
    }
  }
  XYLOVANE_CHECK_EQ(ordering_violations, 0);
  XYLOVANE_CHECK_EQ(continuity_breaks, 0);
  XYLOVANE_CHECK_EQ(timestamp_breaks, 0);

  // Price stays on the tick grid and in a plausible band.
  int off_grid = 0;
  for (std::uint64_t i = 0; i < rows; ++i) {
    const double ticks = close[i] / params.tick_size;
    if (std::fabs(ticks - std::nearbyint(ticks)) > 1e-6) ++off_grid;
    if (close[i] < params.start_price * 0.2 || close[i] > params.start_price * 5.0) ++off_grid;
  }
  XYLOVANE_CHECK_EQ(off_grid, 0);
  XYLOVANE_CHECK(dataset.verify_checksums(nullptr));
  cleanup(path);
}

XYLOVANE_TEST(ticks_respect_properties) {
  const std::string path = xylovane_test::temp_path("ticks-inv");
  xylovane::SyntheticTicksParams params{};
  params.rows_per_chunk = 4096;
  params.threads = 2;
  constexpr std::uint64_t rows = 60'000;
  XYLOVANE_REQUIRE(xylovane::generate_ticks(path, rows, params).ok);

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  const xylovane::MappedDataset& dataset = *opened.dataset;

  const auto ts = dataset.column<std::int64_t>("ts_ns");
  const auto price = dataset.column<double>("price");
  const auto size = dataset.column<double>("size");
  const auto side = dataset.column<std::int8_t>("side");
  const auto type = dataset.column<std::uint8_t>("type");
  const auto seq = dataset.column<std::uint32_t>("seq");
  XYLOVANE_REQUIRE(price.size() == rows);

  const std::int64_t gap = params.bar_interval_ns / params.ticks_per_bar;
  int bad_side = 0, bad_type = 0, bad_seq = 0, bad_price = 0, bad_ts = 0, bad_size = 0;
  for (std::uint64_t i = 0; i < rows; ++i) {
    if (side[i] != 1 && side[i] != -1) ++bad_side;
    if (type[i] > 1) ++bad_type;
    if (seq[i] != static_cast<std::uint32_t>(i)) ++bad_seq;
    if (!(price[i] > params.start_price * 0.2 && price[i] < params.start_price * 5.0)) ++bad_price;
    if (!(size[i] > 0.0)) ++bad_size;
    if (i > 0 && ts[i] - ts[i - 1] != gap) ++bad_ts;
  }
  XYLOVANE_CHECK_EQ(bad_side, 0);
  XYLOVANE_CHECK_EQ(bad_type, 0);
  XYLOVANE_CHECK_EQ(bad_seq, 0);
  XYLOVANE_CHECK_EQ(bad_price, 0);
  XYLOVANE_CHECK_EQ(bad_size, 0);
  XYLOVANE_CHECK_EQ(bad_ts, 0);
  cleanup(path);
}

XYLOVANE_TEST(progress_atomic_tracks_completion) {
  const std::string path = xylovane_test::temp_path("progress");
  xylovane::AtomicProgress progress{0};
  xylovane::SyntheticBarsParams params{};
  params.rows_per_chunk = 2048;
  params.threads = 2;
  constexpr std::uint64_t rows = 20'000;
  xylovane::GenReport report = xylovane::generate_bars(path, rows, params, &progress);
  XYLOVANE_REQUIRE(report.ok);
  XYLOVANE_CHECK_EQ(progress.load(), rows);
  cleanup(path);
}

XYLOVANE_TEST(generation_rejects_invalid_parameters) {
  const std::string path = xylovane_test::temp_path("invalid");
  XYLOVANE_CHECK_EQ(xylovane::generate_bars(path, 0).status, xylovane::StoreStatus::invalid_schema);

  xylovane::SyntheticBarsParams bad{};
  bad.annual_vol = -1.0;
  XYLOVANE_CHECK_EQ(xylovane::generate_bars(path, 100, bad).status, xylovane::StoreStatus::invalid_schema);

  xylovane::SyntheticTicksParams zero_ticks{};
  zero_ticks.ticks_per_bar = 0;
  XYLOVANE_CHECK_EQ(xylovane::generate_ticks(path, 100, zero_ticks).status, xylovane::StoreStatus::invalid_schema);
  XYLOVANE_CHECK(!std::filesystem::exists(path));
}

XYLOVANE_TEST(generation_file_matches_layout) {
  const std::string path = xylovane_test::temp_path("layout-size");
  constexpr std::uint64_t rows = 5'000;
  XYLOVANE_REQUIRE(xylovane::generate_ticks(path, rows).ok);

  xylovane::DatasetSchema schema(rows);
  schema.add_all(std::span<const xylovane::ColumnSpec>(xylovane::kTickSchema));
  const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
  XYLOVANE_REQUIRE(layout.ok());
  XYLOVANE_CHECK_EQ(std::filesystem::file_size(path), layout.layout.file_bytes);
  cleanup(path);
}
