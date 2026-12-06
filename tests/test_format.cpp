// Checks for the on-disk format, layout arithmetic and CRC32C.
#include <cstring>
#include <string>
#include <vector>

#include "xylovane/binary_format.hpp"
#include "xylovane/crc32c.hpp"
#include "xylovane/data_store.hpp"
#include "xylovane/records.hpp"

#include "test_framework.hpp"

namespace {

constexpr std::uint32_t kCrcOf123456789 = 0xE3069283u;

}  // namespace

XYLOVANE_TEST(crc32c_known_vector) {
  const char* digits = "123456789";
  XYLOVANE_CHECK_EQ(xylovane::crc32c(digits, 9), kCrcOf123456789);
  XYLOVANE_CHECK_EQ(xylovane::crc32c(nullptr, 0), 0u);
  XYLOVANE_CHECK_EQ(xylovane::crc32c("", 0), 0u);
}

XYLOVANE_TEST(crc32c_streaming_equals_oneshot) {
  std::string payload;
  for (int i = 0; i < 1000; ++i) payload.push_back(static_cast<char>(i * 37 % 251));
  const std::uint32_t one_shot = xylovane::crc32c(payload.data(), payload.size());
  const std::uint32_t split =
      xylovane::crc32c(payload.data() + 7, payload.size() - 7, xylovane::crc32c(payload.data(), 7));
  XYLOVANE_CHECK_EQ(one_shot, split);

  // Every length 0..40 exercises the 8-byte/tail boundary handling.
  for (std::size_t n = 0; n <= 40; ++n) {
    const std::uint32_t a = xylovane::crc32c(payload.data(), n);
    const std::uint32_t b = xylovane::crc32c(payload.data() + n, 0, xylovane::crc32c(payload.data(), n));
    XYLOVANE_CHECK_EQ(a, b);
  }
}

XYLOVANE_TEST(format_struct_sizes) {
  XYLOVANE_CHECK_EQ(sizeof(xylovane::StoreHeader), xylovane::kHeaderBytes);
  XYLOVANE_CHECK_EQ(sizeof(xylovane::ColumnDesc), 64u);
  XYLOVANE_CHECK_EQ(alignof(xylovane::StoreHeader), 64u);
  XYLOVANE_CHECK_EQ(alignof(xylovane::ColumnDesc), 64u);
  XYLOVANE_CHECK_EQ(sizeof(xylovane::Bar), 48u);
  XYLOVANE_CHECK_EQ(sizeof(xylovane::Tick), 32u);
  XYLOVANE_CHECK_EQ(sizeof(xylovane::kMagic), 8u);
}

XYLOVANE_TEST(element_sizes_match_kinds) {
  XYLOVANE_CHECK_EQ(xylovane::element_size(xylovane::ColumnKind::f64), 8u);
  XYLOVANE_CHECK_EQ(xylovane::element_size(xylovane::ColumnKind::i32), 4u);
  XYLOVANE_CHECK_EQ(xylovane::element_size(xylovane::ColumnKind::u16), 2u);
  XYLOVANE_CHECK_EQ(xylovane::element_size(xylovane::ColumnKind::i8), 1u);
  XYLOVANE_CHECK(xylovane::is_valid_kind(xylovane::ColumnKind::u64));
  XYLOVANE_CHECK(!xylovane::is_valid_kind(static_cast<xylovane::ColumnKind>(200)));
  XYLOVANE_CHECK_EQ(std::string(xylovane::kind_name(xylovane::ColumnKind::f64)), std::string("f64"));
}

XYLOVANE_TEST(bar_and_tick_schemas_map_kinds) {
  for (const xylovane::ColumnSpec& spec : xylovane::kBarSchema) {
    XYLOVANE_CHECK(xylovane::is_valid_kind(spec.kind));
    XYLOVANE_CHECK(!spec.name.empty());
  }
  XYLOVANE_CHECK_EQ(xylovane::kBarSchema[static_cast<std::size_t>(xylovane::BarColumn::close)].kind,
               xylovane::ColumnKind::f64);
  XYLOVANE_CHECK_EQ(xylovane::kTickSchema[static_cast<std::size_t>(xylovane::TickColumn::side)].kind,
               xylovane::ColumnKind::i8);
  XYLOVANE_CHECK_EQ(xylovane::kTickSchema[static_cast<std::size_t>(xylovane::TickColumn::seq)].kind,
               xylovane::ColumnKind::u32);
}

XYLOVANE_TEST(layout_is_cache_line_aligned) {
  xylovane::DatasetSchema schema(1'000);
  schema.add_all(std::span<const xylovane::ColumnSpec>(xylovane::kBarSchema));

  const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
  XYLOVANE_REQUIRE(layout.ok());

  XYLOVANE_CHECK_EQ(layout.layout.data_offset, 128u + 6u * 64u);
  XYLOVANE_CHECK_EQ(layout.layout.offsets.size(), xylovane::kBarColumns);
  for (std::size_t i = 0; i < layout.layout.offsets.size(); ++i) {
    XYLOVANE_CHECK_EQ(layout.layout.offsets[i] % 64, 0u);
    if (i > 0) XYLOVANE_CHECK(layout.layout.offsets[i] > layout.layout.offsets[i - 1]);
  }
  // Last column is ts (8 B) then one 64 B aligned padding run.
  XYLOVANE_CHECK_EQ(layout.layout.file_bytes % 64, 0u);
  XYLOVANE_CHECK(layout.layout.file_bytes >= 128u + 6u * 64u + 1000u * xylovane::kBarRecordBytes);
}

XYLOVANE_TEST(layout_rejects_bad_schemas) {
  {
    xylovane::DatasetSchema empty(10);
    const xylovane::LayoutResult layout = xylovane::compute_layout(empty);
    XYLOVANE_CHECK_EQ(layout.status, xylovane::StoreStatus::invalid_schema);
  }
  {
    xylovane::DatasetSchema schema(10);
    schema.add("a_really_long_column_name_here", xylovane::ColumnKind::f64);
    const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
    XYLOVANE_CHECK_EQ(layout.status, xylovane::StoreStatus::name_too_long);
  }
  {
    xylovane::DatasetSchema schema(10);
    schema.add("price", xylovane::ColumnKind::f64);
    schema.add("price", xylovane::ColumnKind::f64);
    const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
    XYLOVANE_CHECK_EQ(layout.status, xylovane::StoreStatus::duplicate_column);
  }
  {
    xylovane::DatasetSchema schema(10);
    for (std::uint32_t i = 0; i <= xylovane::kMaxColumns; ++i) {
      std::string name = "c";
      name += std::to_string(i);
      schema.add(name, xylovane::ColumnKind::f64);
    }
    const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
    XYLOVANE_CHECK_EQ(layout.status, xylovane::StoreStatus::too_many_columns);
  }
  {
    xylovane::DatasetSchema schema(~std::uint64_t{0} / 4);
    schema.add("price", xylovane::ColumnKind::f64);
    const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
    XYLOVANE_CHECK_EQ(layout.status, xylovane::StoreStatus::invalid_schema);
  }
}

XYLOVANE_TEST(row_count_zero_is_a_valid_layout) {
  xylovane::DatasetSchema schema(0);
  schema.add_all(std::span<const xylovane::ColumnSpec>(xylovane::kTickSchema));
  const xylovane::LayoutResult layout = xylovane::compute_layout(schema);
  XYLOVANE_REQUIRE(layout.ok());
  XYLOVANE_CHECK_EQ(layout.layout.file_bytes, 128u + 6u * 64u);
}
