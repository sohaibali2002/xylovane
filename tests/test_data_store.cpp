// Storage layer: roundtrip, zero-copy guarantees, corruption detection.
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "xylovane/crc32c.hpp"
#include "xylovane/data_store.hpp"
#include "xylovane/records.hpp"

#include "test_framework.hpp"

namespace {

bool patch_byte(const std::string& path, std::uint64_t offset, std::uint8_t value) {
  const int fd = ::open(path.c_str(), O_RDWR);
  if (fd < 0) return false;
  const ssize_t written = ::pwrite(fd, &value, 1, static_cast<off_t>(offset));
  ::close(fd);
  return written == 1;
}

bool truncate_to(const std::string& path, std::uint64_t bytes) {
  return ::truncate(path.c_str(), static_cast<off_t>(bytes)) == 0;
}

std::string copy_of(const std::string& source, const char* tag) {
  const std::string target = xylovane_test::temp_path(tag);
  std::error_code ec;
  std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, ec);
  return ec ? std::string() : target;
}

void cleanup(const std::string& path) {
  if (!path.empty()) ::unlink(path.c_str());
}

// Writes a small bar dataset with a known pattern; returns false on failure.
bool write_sample_bars(const std::string& path, std::size_t rows) {
  xylovane::DatasetSchema schema(rows);
  schema.add_all(std::span<const xylovane::ColumnSpec>(xylovane::kBarSchema));

  xylovane::WriterResult created = xylovane::DatasetFileWriter::create(path, schema);
  if (!created.ok()) return false;

  xylovane::DatasetFileWriter& writer = *created.writer;
  std::span<std::int64_t> ts = writer.column<std::int64_t>("ts_ns");
  std::span<double> open = writer.column<double>("open");
  std::span<double> high = writer.column<double>("high");
  std::span<double> low = writer.column<double>("low");
  std::span<double> close = writer.column<double>("close");
  std::span<double> volume = writer.column<double>("volume");

  for (std::size_t i = 0; i < rows; ++i) {
    const double base = 100.0 + static_cast<double>(i) * 0.25;
    ts[i] = 1'700'000'000'000'000'000LL + static_cast<std::int64_t>(i) * 1'000'000'000LL;
    open[i] = base;
    high[i] = base + 1.5;
    low[i] = base - 1.25;
    close[i] = base + 0.5;
    volume[i] = 1000.0 + static_cast<double>(i);
  }
  return writer.commit();
}

}  // namespace

XYLOVANE_TEST(writer_roundtrip_is_exact) {
  const std::string path = xylovane_test::temp_path("roundtrip");
  constexpr std::size_t rows = 4096;
  XYLOVANE_REQUIRE(write_sample_bars(path, rows));

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  const xylovane::MappedDataset& dataset = *opened.dataset;

  XYLOVANE_CHECK_EQ(dataset.rows(), rows);
  XYLOVANE_CHECK_EQ(dataset.column_count(), xylovane::kBarColumns);
  XYLOVANE_CHECK_EQ(dataset.header().format_version, xylovane::kFormatVersion);
  XYLOVANE_CHECK_EQ(dataset.header().column_table_offset, xylovane::kColumnTableOffset);

  const std::span<const std::int64_t> ts = dataset.column<std::int64_t>("ts_ns");
  const std::span<const double> close = dataset.column<double>("close");
  const std::span<const double> volume = dataset.column<double>("volume");
  XYLOVANE_REQUIRE(ts.size() == rows);
  XYLOVANE_REQUIRE(close.size() == rows);
  XYLOVANE_REQUIRE(volume.size() == rows);

  for (std::size_t i = 0; i < rows; ++i) {
    XYLOVANE_CHECK_EQ(ts[i], 1'700'000'000'000'000'000LL + static_cast<std::int64_t>(i) * 1'000'000'000LL);
    XYLOVANE_CHECK_EQ(close[i], 100.0 + static_cast<double>(i) * 0.25 + 0.5);
    XYLOVANE_CHECK_EQ(volume[i], 1000.0 + static_cast<double>(i));
  }

  // Zero copy: every column span must point inside the single mapping.
  const auto* begin = dataset.base();
  const auto* end = begin + dataset.mapped_bytes();
  for (std::uint32_t i = 0; i < dataset.column_count(); ++i) {
    const auto* data = static_cast<const std::uint8_t*>(dataset.column_data(i));
    XYLOVANE_CHECK(data >= begin && data < end);
    XYLOVANE_CHECK_EQ(reinterpret_cast<std::uintptr_t>(data) % 64, 0u);
    XYLOVANE_CHECK_EQ(dataset.column_data(i), static_cast<const void*>(begin + dataset.column_desc(i).offset));
  }

  XYLOVANE_CHECK(dataset.verify_checksums(nullptr));
  cleanup(path);
}

XYLOVANE_TEST(column_lookup_by_name_and_role) {
  const std::string path = xylovane_test::temp_path("lookup");
  XYLOVANE_REQUIRE(write_sample_bars(path, 128));

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  const xylovane::MappedDataset& dataset = *opened.dataset;

  XYLOVANE_CHECK_EQ(dataset.find("close"), static_cast<std::int32_t>(xylovane::BarColumn::close));
  XYLOVANE_CHECK_EQ(dataset.find("nope"), -1);
  XYLOVANE_CHECK_EQ(dataset.find_role(xylovane::ColumnRole::timestamp), 0);
  XYLOVANE_CHECK_EQ(dataset.find_role(xylovane::ColumnRole::price, 0), 1);   // open
  XYLOVANE_CHECK_EQ(dataset.find_role(xylovane::ColumnRole::price, 3), 4);   // close
  XYLOVANE_CHECK_EQ(dataset.find_role(xylovane::ColumnRole::price, 4), -1);

  // Kind mismatch yields an empty view instead of reinterpreting bytes.
  const std::span<const double> wrong = dataset.column<double>("ts_ns");
  XYLOVANE_CHECK(wrong.empty());
  const std::span<const std::int64_t> right = dataset.column<std::int64_t>("ts_ns");
  XYLOVANE_CHECK_EQ(right.size(), 128u);
  cleanup(path);
}

XYLOVANE_TEST(zero_row_dataset_roundtrips) {
  const std::string path = xylovane_test::temp_path("empty");
  XYLOVANE_REQUIRE(write_sample_bars(path, 0));

  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  XYLOVANE_CHECK_EQ(opened.dataset->rows(), 0u);
  XYLOVANE_CHECK(opened.dataset->column<double>("close").empty());
  XYLOVANE_CHECK(opened.dataset->verify_checksums(nullptr));
  cleanup(path);
}

XYLOVANE_TEST(writer_abort_leaves_no_file) {
  const std::string path = xylovane_test::temp_path("abort");
  xylovane::DatasetSchema schema(16);
  schema.add_all(std::span<const xylovane::ColumnSpec>(xylovane::kTickSchema));
  {
    xylovane::WriterResult created = xylovane::DatasetFileWriter::create(path, schema);
    XYLOVANE_REQUIRE(created.ok());
    created.writer->abort();
  }
  XYLOVANE_CHECK(!std::filesystem::exists(path));
  XYLOVANE_CHECK(!xylovane::MappedDataset::open(path).ok());
}

XYLOVANE_TEST(open_rejects_missing_and_foreign_files) {
  XYLOVANE_CHECK(!xylovane::MappedDataset::open("/tmp/xylovane-does-not-exist-12345.xylovane").ok());

  const std::string foreign = xylovane_test::temp_path("foreign");
  {
    FILE* file = std::fopen(foreign.c_str(), "wb");
    XYLOVANE_REQUIRE(file != nullptr);
    std::vector<char> junk(512, 'Q');
    XYLOVANE_CHECK_EQ(std::fwrite(junk.data(), 1, junk.size(), file), junk.size());
    std::fclose(file);
  }
  const xylovane::StoreResult result = xylovane::MappedDataset::open(foreign);
  XYLOVANE_CHECK_EQ(result.status, xylovane::StoreStatus::bad_magic);
  cleanup(foreign);
}

XYLOVANE_TEST(corruption_is_detected) {
  const std::string path = xylovane_test::temp_path("corrupt");
  XYLOVANE_REQUIRE(write_sample_bars(path, 512));

  // 1. Header: row_count lives at byte 24 and is covered by the header CRC.
  const std::string header_damage = copy_of(path, "header");
  XYLOVANE_REQUIRE(!header_damage.empty());
  XYLOVANE_REQUIRE(patch_byte(header_damage, 24, 0x7F));
  XYLOVANE_CHECK_EQ(xylovane::MappedDataset::open(header_damage).status, xylovane::StoreStatus::bad_header_crc);
  cleanup(header_damage);

  // 2. Column table: first byte of the first column name.
  const std::string table_damage = copy_of(path, "table");
  XYLOVANE_REQUIRE(!table_damage.empty());
  XYLOVANE_REQUIRE(patch_byte(table_damage, xylovane::kColumnTableOffset, 0x58));
  XYLOVANE_CHECK_EQ(xylovane::MappedDataset::open(table_damage).status, xylovane::StoreStatus::bad_table_crc);
  cleanup(table_damage);

  // 3. Column payload: opens fine (pages are mapped lazily), caught by checksums.
  const std::string data_damage = copy_of(path, "data");
  XYLOVANE_REQUIRE(!data_damage.empty());
  XYLOVANE_REQUIRE(patch_byte(data_damage, 128 + 6 * 64 + 8 * 100, 0xAB));
  xylovane::StoreResult damaged = xylovane::MappedDataset::open(data_damage);
  XYLOVANE_REQUIRE(damaged.ok());
  std::string error;
  XYLOVANE_CHECK(!damaged.dataset->verify_checksums(&error));
  XYLOVANE_CHECK(error.find("checksum") != std::string::npos);
  cleanup(data_damage);

  // 4. Truncation.
  const std::string short_file = copy_of(path, "short");
  XYLOVANE_REQUIRE(!short_file.empty());
  XYLOVANE_REQUIRE(truncate_to(short_file, 100));
  XYLOVANE_CHECK_EQ(xylovane::MappedDataset::open(short_file).status, xylovane::StoreStatus::too_small);
  cleanup(short_file);

  const std::string clipped = copy_of(path, "clipped");
  XYLOVANE_REQUIRE(!clipped.empty());
  XYLOVANE_REQUIRE(truncate_to(clipped, 600));
  XYLOVANE_CHECK_EQ(xylovane::MappedDataset::open(clipped).status, xylovane::StoreStatus::bad_layout);
  cleanup(clipped);

  cleanup(path);
}

XYLOVANE_TEST(commit_is_atomic_and_replaces_target) {
  const std::string path = xylovane_test::temp_path("atomic");
  XYLOVANE_REQUIRE(write_sample_bars(path, 64));
  XYLOVANE_REQUIRE(write_sample_bars(path, 32));
  xylovane::StoreResult opened = xylovane::MappedDataset::open(path);
  XYLOVANE_REQUIRE(opened.ok());
  XYLOVANE_CHECK_EQ(opened.dataset->rows(), 32u);
  cleanup(path);
}

XYLOVANE_TEST(file_size_matches_declared_layout) {
  const std::string path = xylovane_test::temp_path("size");
  constexpr std::size_t rows = 1000;
  XYLOVANE_REQUIRE(write_sample_bars(path, rows));

  xylovane::DatasetSchema schema(rows);
  schema.add_all(std::span<const xylovane::ColumnSpec>(xylovane::kBarSchema));
  const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
  XYLOVANE_REQUIRE(layout.ok());
  XYLOVANE_CHECK_EQ(std::filesystem::file_size(path), layout.layout.file_bytes);
  cleanup(path);
}
