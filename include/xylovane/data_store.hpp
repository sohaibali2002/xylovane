// Memory-mapped columnar dataset: the storage layer of the engine.
//
// Write path:   DatasetFileWriter::create() ftruncates the target to its final
//               size and maps it writable. Callers fill the columns in place
//               through std::span views, then commit() seals the header and
//               atomically renames the file into place.
//
// Read path:    MappedDataset::open() maps the file read-only and validates it.
//               Columns are std::span<const T> pointing straight into the
//               mapping: no deserialisation, no copies, no allocation.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "xylovane/aligned.hpp"
#include "xylovane/binary_format.hpp"

namespace xylovane {

// ---------------------------------------------------------------- schema --
class DatasetSchema {
 public:
  explicit DatasetSchema(std::uint64_t rows = 0) noexcept : rows_(rows) {}

  DatasetSchema& add(std::string_view name, ColumnKind kind,
                     ColumnRole role = ColumnRole::other);
  DatasetSchema& add_all(std::span<const ColumnSpec> specs);
  DatasetSchema& set_rows(std::uint64_t rows) noexcept {
    rows_ = rows;
    return *this;
  }

  [[nodiscard]] std::uint64_t rows() const noexcept { return rows_; }
  [[nodiscard]] std::size_t size() const noexcept { return columns_.size(); }
  [[nodiscard]] const std::string& name(std::size_t index) const { return columns_[index].name; }
  [[nodiscard]] ColumnKind kind(std::size_t index) const noexcept { return columns_[index].kind; }
  [[nodiscard]] ColumnRole role(std::size_t index) const noexcept { return columns_[index].role; }

 private:
  struct Entry {
    std::string name;
    ColumnKind kind = ColumnKind::f64;
    ColumnRole role = ColumnRole::other;
  };

  std::uint64_t rows_ = 0;
  std::vector<Entry> columns_;
};

// ---------------------------------------------------------------- layout --
struct StoreLayout {
  std::vector<std::uint64_t> offsets;  // absolute file offset per column
  std::uint64_t data_offset = 0;
  std::uint64_t file_bytes = 0;
};

struct LayoutResult {
  StoreLayout layout;
  StoreStatus status = StoreStatus::ok;
  std::string message;

  [[nodiscard]] bool ok() const noexcept { return status == StoreStatus::ok; }
};

LayoutResult compute_layout(const DatasetSchema& schema);

// ---------------------------------------------------------------- writer --
class DatasetFileWriter;

struct WriterResult {
  std::unique_ptr<DatasetFileWriter> writer;
  StoreStatus status = StoreStatus::ok;
  std::string message;

  [[nodiscard]] bool ok() const noexcept {
    return status == StoreStatus::ok && writer != nullptr;
  }
};

class DatasetFileWriter {
 public:
  // Creates `path` (replacing it atomically on commit). The file is sized and
  // mapped immediately; callers write columns in place.
  static WriterResult create(std::string_view path, const DatasetSchema& schema,
                             bool compute_checksums = true);

  ~DatasetFileWriter();
  DatasetFileWriter(const DatasetFileWriter&) = delete;
  DatasetFileWriter& operator=(const DatasetFileWriter&) = delete;

  [[nodiscard]] std::uint64_t rows() const noexcept { return schema_.rows(); }
  [[nodiscard]] std::size_t column_count() const noexcept { return descs_.size(); }
  [[nodiscard]] std::int32_t column_index(std::string_view name) const noexcept;
  [[nodiscard]] std::uint64_t file_bytes() const noexcept { return layout_.file_bytes; }
  [[nodiscard]] const std::string& error() const noexcept { return error_; }

  [[nodiscard]] void* column_data(std::size_t index) const noexcept;
  [[nodiscard]] std::uint64_t column_bytes(std::size_t index) const noexcept;

  // Empty span when the index is out of range or the kind does not match.
  template <class T>
  [[nodiscard]] std::span<T> column(std::size_t index) const noexcept {
    if (index >= descs_.size()) return {};
    if (descs_[index].kind != static_cast<std::uint8_t>(column_kind_v<T>)) return {};
    return std::span<T>(static_cast<T*>(column_data(index)),
                        static_cast<std::size_t>(descs_[index].count));
  }

  template <class T>
  [[nodiscard]] std::span<T> column(std::string_view name) const noexcept {
    const std::int32_t index = column_index(name);
    if (index < 0) return {};
    return column<T>(static_cast<std::size_t>(index));
  }

  // Seals the header + column table, syncs, atomically renames to the target
  // path. Returns false and sets error() on failure; the temp file is removed.
  bool commit() noexcept;
  void abort() noexcept;

 private:
  DatasetFileWriter() = default;
  void release() noexcept;

  DatasetSchema schema_;
  StoreLayout layout_;
  std::vector<ColumnDesc> descs_;
  std::string final_path_;
  std::string temp_path_;
  std::string error_;
  void* base_ = nullptr;
  std::uint64_t mapped_bytes_ = 0;
  int fd_ = -1;
  bool compute_checksums_ = true;
  bool committed_ = false;
};

// ---------------------------------------------------------------- reader --
class MappedDataset;

struct StoreResult {
  std::unique_ptr<MappedDataset> dataset;
  StoreStatus status = StoreStatus::ok;
  std::string message;

  [[nodiscard]] bool ok() const noexcept {
    return status == StoreStatus::ok && dataset != nullptr;
  }
};

class MappedDataset {
 public:
  enum class Advice { sequential, random, willneed };

  // Maps and validates a dataset. Validation covers magic, version, endianness,
  // header and table checksums, and every column's bounds/alignment/stride.
  static StoreResult open(std::string_view path);

  ~MappedDataset();
  MappedDataset(const MappedDataset&) = delete;
  MappedDataset& operator=(const MappedDataset&) = delete;

  [[nodiscard]] std::uint64_t rows() const noexcept { return header_.row_count; }
  [[nodiscard]] std::uint32_t column_count() const noexcept { return header_.column_count; }
  [[nodiscard]] const StoreHeader& header() const noexcept { return header_; }
  [[nodiscard]] const ColumnDesc& column_desc(std::uint32_t index) const noexcept {
    return columns_[index];
  }
  [[nodiscard]] const std::uint8_t* base() const noexcept { return base_; }
  [[nodiscard]] std::uint64_t mapped_bytes() const noexcept { return mapped_bytes_; }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }

  [[nodiscard]] std::int32_t find(std::string_view name) const noexcept;
  [[nodiscard]] std::int32_t find_role(ColumnRole role, std::uint32_t nth = 0) const noexcept;

  [[nodiscard]] const void* column_data(std::uint32_t index) const noexcept;
  [[nodiscard]] std::uint64_t column_bytes(std::uint32_t index) const noexcept;

  template <class T>
  [[nodiscard]] std::span<const T> column(std::uint32_t index) const noexcept {
    if (index >= columns_.size()) return {};
    if (columns_[index].kind != static_cast<std::uint8_t>(column_kind_v<T>)) return {};
    return std::span<const T>(static_cast<const T*>(column_data(index)),
                              static_cast<std::size_t>(columns_[index].count));
  }

  template <class T>
  [[nodiscard]] std::span<const T> column(std::string_view name) const noexcept {
    const std::int32_t index = find(name);
    if (index < 0) return {};
    return column<T>(static_cast<std::uint32_t>(index));
  }

  template <class T>
  [[nodiscard]] std::span<const T> column_by_role(ColumnRole role,
                                                  std::uint32_t nth = 0) const noexcept {
    const std::int32_t index = find_role(role, nth);
    if (index < 0) return {};
    return column<T>(static_cast<std::uint32_t>(index));
  }

  // Recomputes every column checksum present in the table. On mismatch fills
  // `error` (when non-null) with the failing column name.
  bool verify_checksums(std::string* error = nullptr) const;

  // madvise hints; does not change the mapping's logical contents.
  bool advise(Advice advice) const noexcept;

 private:
  MappedDataset() = default;
  void release() noexcept;

  std::string path_;
  StoreHeader header_{};
  std::vector<ColumnDesc> columns_;
  const std::uint8_t* base_ = nullptr;
  std::uint64_t mapped_bytes_ = 0;
  int fd_ = -1;
};

}  // namespace xylovane
