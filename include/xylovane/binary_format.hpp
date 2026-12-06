// On-disk layout of a Xylovane dataset.
//
// Structure of arrays, cache-line aligned, little endian, no per-record
// headers and no pointers: a dataset is a 128 byte header, a table of 64 byte
// column descriptors and then each column as one contiguous, 64 byte aligned
// run of elements. The file is therefore directly usable as a read-only
// mapping - reading a dataset costs one mmap, never a parse.
//
//   offset 0                      StoreHeader            (128 B)
//   offset 128                    ColumnDesc[column_count] (64 B each)
//   offset 128 + 64*n             column 0 payload       (64 B aligned)
//                                 column 1 payload
//                                 ...
//
// Every offset recorded in the header is absolute, so the file maps at any
// address and stays valid across machines of either endianness (validated on
// open).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "xylovane/platform.hpp"

namespace xylovane {

inline constexpr char kMagic[8] = {'X', 'Y', 'L', 'O', 'V', 'A', 'N', 'E'};
inline constexpr std::uint32_t kFormatVersion = 1;
inline constexpr std::uint32_t kEndianTag = 0x01020304u;
inline constexpr std::size_t kHeaderBytes = 128;
inline constexpr std::size_t kColumnTableOffset = 128;
inline constexpr std::size_t kColumnAlign = 64;
inline constexpr std::uint32_t kMaxColumns = 64;
inline constexpr std::size_t kColumnNameCapacity = 24;

enum class ColumnKind : std::uint8_t {
  f64 = 0,
  f32 = 1,
  i64 = 2,
  i32 = 3,
  u64 = 4,
  u32 = 5,
  u16 = 6,
  i16 = 7,
  u8 = 8,
  i8 = 9,
};

enum class ColumnRole : std::uint8_t {
  other = 0,
  timestamp = 1,
  price = 2,
  volume = 3,
  side = 4,
  flag = 5,
  seq = 6,
};

inline constexpr std::size_t element_size(ColumnKind kind) noexcept {
  switch (kind) {
    case ColumnKind::f64:
    case ColumnKind::i64:
    case ColumnKind::u64:
      return 8;
    case ColumnKind::f32:
    case ColumnKind::i32:
    case ColumnKind::u32:
      return 4;
    case ColumnKind::u16:
    case ColumnKind::i16:
      return 2;
    case ColumnKind::u8:
    case ColumnKind::i8:
      return 1;
  }
  return 0;
}

inline constexpr bool is_valid_kind(ColumnKind kind) noexcept {
  return element_size(kind) != 0;
}

inline constexpr const char* kind_name(ColumnKind kind) noexcept {
  switch (kind) {
    case ColumnKind::f64: return "f64";
    case ColumnKind::f32: return "f32";
    case ColumnKind::i64: return "i64";
    case ColumnKind::i32: return "i32";
    case ColumnKind::u64: return "u64";
    case ColumnKind::u32: return "u32";
    case ColumnKind::u16: return "u16";
    case ColumnKind::i16: return "i16";
    case ColumnKind::u8: return "u8";
    case ColumnKind::i8: return "i8";
  }
  return "invalid";
}

inline constexpr const char* role_name(ColumnRole role) noexcept {
  switch (role) {
    case ColumnRole::other: return "other";
    case ColumnRole::timestamp: return "timestamp";
    case ColumnRole::price: return "price";
    case ColumnRole::volume: return "volume";
    case ColumnRole::side: return "side";
    case ColumnRole::flag: return "flag";
    case ColumnRole::seq: return "seq";
  }
  return "invalid";
}

// Maps a C++ element type to its on-disk kind.
template <class T>
struct column_kind_of;
template <> struct column_kind_of<double> { static constexpr ColumnKind value = ColumnKind::f64; };
template <> struct column_kind_of<float> { static constexpr ColumnKind value = ColumnKind::f32; };
template <> struct column_kind_of<std::int64_t> { static constexpr ColumnKind value = ColumnKind::i64; };
template <> struct column_kind_of<std::int32_t> { static constexpr ColumnKind value = ColumnKind::i32; };
template <> struct column_kind_of<std::uint64_t> { static constexpr ColumnKind value = ColumnKind::u64; };
template <> struct column_kind_of<std::uint32_t> { static constexpr ColumnKind value = ColumnKind::u32; };
template <> struct column_kind_of<std::uint16_t> { static constexpr ColumnKind value = ColumnKind::u16; };
template <> struct column_kind_of<std::int16_t> { static constexpr ColumnKind value = ColumnKind::i16; };
template <> struct column_kind_of<std::uint8_t> { static constexpr ColumnKind value = ColumnKind::u8; };
template <> struct column_kind_of<std::int8_t> { static constexpr ColumnKind value = ColumnKind::i8; };

template <class T>
inline constexpr ColumnKind column_kind_v = column_kind_of<T>::value;

// One declared column. `name` must outlive the schema (string literals).
struct ColumnSpec {
  std::string_view name;
  ColumnKind kind;
  ColumnRole role = ColumnRole::other;
};

inline constexpr std::uint32_t kColumnFlagDataCrc = 1u << 0;
inline constexpr std::uint32_t kColumnFlagSorted = 1u << 1;  // timestamps ascending

struct alignas(kColumnAlign) StoreHeader {
  char magic[8];
  std::uint32_t format_version;
  std::uint32_t endian_tag;
  std::uint32_t column_count;
  std::uint32_t flags;
  std::uint64_t row_count;
  std::uint64_t column_table_offset;
  std::uint64_t column_table_bytes;
  std::uint64_t data_offset;
  std::uint64_t data_bytes;
  std::uint64_t file_bytes;
  std::uint64_t created_unix_ns;
  std::uint32_t column_table_crc32c;
  std::uint32_t header_crc32c;  // computed with this field zeroed
  std::uint64_t reserved[5];
};

struct alignas(kColumnAlign) ColumnDesc {
  char name[kColumnNameCapacity];  // NUL terminated, validated on open
  std::uint8_t kind;
  std::uint8_t role;
  std::uint16_t flags;
  std::uint32_t elem_size;
  std::uint64_t offset;  // absolute, 64 byte aligned
  std::uint64_t count;   // elements; equal to header.row_count
  std::uint64_t stride;  // bytes between elements; equals elem_size (SoA only)
  std::uint32_t data_crc32c;
  std::uint32_t reserved;
};

static_assert(sizeof(StoreHeader) == kHeaderBytes, "StoreHeader must be exactly 128 bytes");
static_assert(sizeof(ColumnDesc) == 64, "ColumnDesc must be exactly 64 bytes");
static_assert(alignof(StoreHeader) == 64);
static_assert(alignof(ColumnDesc) == 64);

enum class StoreStatus : std::int32_t {
  ok = 0,
  open_failed = 1,
  stat_failed = 2,
  empty_file = 3,
  map_failed = 4,
  too_small = 5,
  bad_magic = 6,
  bad_version = 7,
  bad_endian = 8,
  bad_header_crc = 9,
  bad_table_crc = 10,
  bad_layout = 11,
  bad_column = 12,
  unsupported_kind = 13,
  too_many_columns = 14,
  name_too_long = 15,
  duplicate_column = 16,
  invalid_schema = 17,
  write_failed = 18,
  truncate_failed = 19,
  sync_failed = 20,
  rename_failed = 21,
  kind_mismatch = 22,
  data_crc_mismatch = 23,
  unsupported = 24,
  not_open = 25,
};

inline constexpr const char* status_message(StoreStatus status) noexcept {
  switch (status) {
    case StoreStatus::ok: return "ok";
    case StoreStatus::open_failed: return "cannot open file";
    case StoreStatus::stat_failed: return "cannot stat file";
    case StoreStatus::empty_file: return "file is empty";
    case StoreStatus::map_failed: return "mmap failed";
    case StoreStatus::too_small: return "file smaller than a dataset header";
    case StoreStatus::bad_magic: return "not a Xylovane dataset (bad magic)";
    case StoreStatus::bad_version: return "unsupported format version";
    case StoreStatus::bad_endian: return "dataset written on the opposite endianness";
    case StoreStatus::bad_header_crc: return "header checksum mismatch";
    case StoreStatus::bad_table_crc: return "column table checksum mismatch";
    case StoreStatus::bad_layout: return "column layout outside the file";
    case StoreStatus::bad_column: return "malformed column descriptor";
    case StoreStatus::unsupported_kind: return "unknown column kind";
    case StoreStatus::too_many_columns: return "too many columns";
    case StoreStatus::name_too_long: return "column name too long";
    case StoreStatus::duplicate_column: return "duplicate column name";
    case StoreStatus::invalid_schema: return "invalid schema";
    case StoreStatus::write_failed: return "write failed";
    case StoreStatus::truncate_failed: return "cannot size the output file";
    case StoreStatus::sync_failed: return "msync failed";
    case StoreStatus::rename_failed: return "cannot move the temporary file into place";
    case StoreStatus::kind_mismatch: return "column kind does not match the requested type";
    case StoreStatus::data_crc_mismatch: return "column data checksum mismatch";
    case StoreStatus::unsupported: return "unsupported operation";
    case StoreStatus::not_open: return "dataset is not open";
  }
  return "unknown status";
}

}  // namespace xylovane
