// Memory-mapped SoA dataset implementation.
//
// Zero-copy contract:
//   * a dataset is one mmap; every column span points into it;
//   * no per-record decoding, no intermediate buffers, no heap in the hot path;
//   * the writer fills the mapped file directly, so generation never makes a
//     second pass through user-space memory.
#include "xylovane/data_store.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <utility>

#include "xylovane/crc32c.hpp"

namespace xylovane {
namespace {

std::string errno_message(const char* what) {
  return std::string(what) + " failed: " + std::strerror(errno);
}

std::uint64_t now_unix_ns() noexcept {
  timespec ts{};
  if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

constexpr bool mul_overflows(std::uint64_t a, std::uint64_t b) noexcept {
  return b != 0 && a > std::numeric_limits<std::uint64_t>::max() / b;
}

}  // namespace

// ---------------------------------------------------------------- schema --
DatasetSchema& DatasetSchema::add(std::string_view name, ColumnKind kind, ColumnRole role) {
  columns_.push_back(Entry{std::string(name), kind, role});
  return *this;
}

DatasetSchema& DatasetSchema::add_all(std::span<const ColumnSpec> specs) {
  columns_.reserve(columns_.size() + specs.size());
  for (const ColumnSpec& spec : specs) {
    columns_.push_back(Entry{std::string(spec.name), spec.kind, spec.role});
  }
  return *this;
}

// ---------------------------------------------------------------- layout --
LayoutResult compute_layout(const DatasetSchema& schema) {
  LayoutResult result;

  if (schema.size() == 0) {
    result.status = StoreStatus::invalid_schema;
    result.message = "schema has no columns";
    return result;
  }
  if (schema.size() > kMaxColumns) {
    result.status = StoreStatus::too_many_columns;
    result.message = "schema has " + std::to_string(schema.size()) + " columns, maximum is " +
                     std::to_string(kMaxColumns);
    return result;
  }

  const std::uint64_t rows = schema.rows();

  for (std::size_t i = 0; i < schema.size(); ++i) {
    const std::string& name = schema.name(i);
    if (name.empty() || name.size() >= kColumnNameCapacity || name.find('\0') != std::string::npos) {
      result.status = StoreStatus::name_too_long;
      result.message = "column name '" + name + "' must be 1.." +
                       std::to_string(kColumnNameCapacity - 1) + " characters";
      return result;
    }
    if (!is_valid_kind(schema.kind(i))) {
      result.status = StoreStatus::unsupported_kind;
      result.message = "column '" + name + "' has an unknown kind";
      return result;
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (schema.name(j) == name) {
        result.status = StoreStatus::duplicate_column;
        result.message = "duplicate column name '" + name + "'";
        return result;
      }
    }
  }

  std::uint64_t offset = align_up(kColumnTableOffset + schema.size() * sizeof(ColumnDesc),
                                  static_cast<std::size_t>(kColumnAlign));
  result.layout.data_offset = offset;
  result.layout.offsets.resize(schema.size());

  for (std::size_t i = 0; i < schema.size(); ++i) {
    const std::uint64_t elem = element_size(schema.kind(i));
    if (mul_overflows(rows, elem) ||
        offset > std::numeric_limits<std::uint64_t>::max() - rows * elem) {
      result.status = StoreStatus::invalid_schema;
      result.message = "dataset too large: " + std::to_string(rows) + " rows x " +
                       std::to_string(elem) + " bytes";
      return result;
    }
    result.layout.offsets[i] = offset;
    offset = align_up(offset + rows * elem, static_cast<std::size_t>(kColumnAlign));
  }

  result.layout.file_bytes = offset;
  return result;
}

// ---------------------------------------------------------------- writer --
DatasetFileWriter::~DatasetFileWriter() {
  if (!committed_) abort();
  release();
}

void DatasetFileWriter::release() noexcept {
  if (base_ != nullptr) {
    ::munmap(base_, static_cast<std::size_t>(mapped_bytes_));
    base_ = nullptr;
  }
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

void DatasetFileWriter::abort() noexcept {
  release();
  if (!committed_ && !temp_path_.empty()) {
    ::unlink(temp_path_.c_str());
  }
}

WriterResult DatasetFileWriter::create(std::string_view path, const DatasetSchema& schema,
                                      bool compute_checksums) {
  WriterResult result;

  if (path.empty()) {
    result.status = StoreStatus::invalid_schema;
    result.message = "empty output path";
    return result;
  }

  LayoutResult layout = compute_layout(schema);
  if (!layout.ok()) {
    result.status = layout.status;
    result.message = std::move(layout.message);
    return result;
  }

  auto writer = std::unique_ptr<DatasetFileWriter>(new DatasetFileWriter());
  writer->schema_ = schema;
  writer->layout_ = layout.layout;
  writer->compute_checksums_ = compute_checksums;
  writer->final_path_ = std::string(path);

  // Unique temp name next to the target so the final rename stays on one
  // filesystem and is therefore atomic.
  static std::atomic<std::uint64_t> sequence{0};
  writer->temp_path_ = writer->final_path_ + ".tmp." + std::to_string(::getpid()) + "." +
                       std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));

  writer->descs_.assign(schema.size(), ColumnDesc{});
  for (std::size_t i = 0; i < schema.size(); ++i) {
    ColumnDesc& desc = writer->descs_[i];
    const std::string& name = schema.name(i);
    std::memcpy(desc.name, name.data(), name.size());
    desc.name[name.size()] = '\0';
    desc.kind = static_cast<std::uint8_t>(schema.kind(i));
    desc.role = static_cast<std::uint8_t>(schema.role(i));
    desc.elem_size = static_cast<std::uint32_t>(element_size(schema.kind(i)));
    desc.offset = writer->layout_.offsets[i];
    desc.count = schema.rows();
    desc.stride = desc.elem_size;
  }

  const int fd = ::open(writer->temp_path_.c_str(), O_RDWR | O_CREAT | O_EXCL, 0644);
  if (fd < 0) {
    result.status = StoreStatus::open_failed;
    result.message = errno_message("open");
    return result;
  }
  writer->fd_ = fd;

  if (::ftruncate(fd, static_cast<off_t>(writer->layout_.file_bytes)) != 0) {
    result.status = StoreStatus::truncate_failed;
    result.message = errno_message("ftruncate");
    return result;
  }

  void* base = ::mmap(nullptr, static_cast<std::size_t>(writer->layout_.file_bytes),
                      PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (base == MAP_FAILED) {
    result.status = StoreStatus::map_failed;
    result.message = errno_message("mmap");
    return result;
  }
  writer->base_ = base;
  writer->mapped_bytes_ = writer->layout_.file_bytes;
  ::madvise(base, static_cast<std::size_t>(writer->mapped_bytes_), MADV_SEQUENTIAL);

  result.writer = std::move(writer);
  return result;
}

std::int32_t DatasetFileWriter::column_index(std::string_view name) const noexcept {
  for (std::size_t i = 0; i < descs_.size(); ++i) {
    if (name == std::string_view(descs_[i].name)) return static_cast<std::int32_t>(i);
  }
  return -1;
}

void* DatasetFileWriter::column_data(std::size_t index) const noexcept {
  if (base_ == nullptr || index >= descs_.size()) return nullptr;
  return static_cast<std::uint8_t*>(base_) + descs_[index].offset;
}

std::uint64_t DatasetFileWriter::column_bytes(std::size_t index) const noexcept {
  if (index >= descs_.size()) return 0;
  return descs_[index].count * descs_[index].elem_size;
}

bool DatasetFileWriter::commit() noexcept {
  if (committed_) return true;
  if (base_ == nullptr) {
    error_ = "writer already released";
    return false;
  }

  for (std::size_t i = 0; i < descs_.size(); ++i) {
    if (compute_checksums_) {
      descs_[i].flags |= kColumnFlagDataCrc;
      descs_[i].data_crc32c = crc32c(column_data(i), column_bytes(i));
    } else {
      descs_[i].flags &= static_cast<std::uint16_t>(~kColumnFlagDataCrc);
      descs_[i].data_crc32c = 0;
    }
  }

  auto* base = static_cast<std::uint8_t*>(base_);
  std::memcpy(base + kColumnTableOffset, descs_.data(), descs_.size() * sizeof(ColumnDesc));

  StoreHeader header{};
  std::memcpy(header.magic, kMagic, sizeof(kMagic));
  header.format_version = kFormatVersion;
  header.endian_tag = kEndianTag;
  header.column_count = static_cast<std::uint32_t>(descs_.size());
  header.flags = compute_checksums_ ? 1u : 0u;
  header.row_count = schema_.rows();
  header.column_table_offset = kColumnTableOffset;
  header.column_table_bytes = descs_.size() * sizeof(ColumnDesc);
  header.data_offset = layout_.data_offset;
  header.data_bytes = layout_.file_bytes - layout_.data_offset;
  header.file_bytes = layout_.file_bytes;
  header.created_unix_ns = now_unix_ns();
  header.column_table_crc32c = crc32c(base + kColumnTableOffset, header.column_table_bytes);
  header.header_crc32c = 0;
  header.header_crc32c = crc32c(&header, sizeof(header));

  std::memcpy(base, &header, sizeof(header));

  if (::msync(base_, static_cast<std::size_t>(mapped_bytes_), MS_SYNC) != 0) {
    error_ = errno_message("msync");
    abort();
    return false;
  }
  release();

  if (::rename(temp_path_.c_str(), final_path_.c_str()) != 0) {
    error_ = errno_message("rename");
    ::unlink(temp_path_.c_str());
    return false;
  }

  committed_ = true;
  return true;
}

// ---------------------------------------------------------------- reader --
MappedDataset::~MappedDataset() { release(); }

void MappedDataset::release() noexcept {
  if (base_ != nullptr) {
    ::munmap(const_cast<std::uint8_t*>(base_), static_cast<std::size_t>(mapped_bytes_));
    base_ = nullptr;
  }
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

StoreResult MappedDataset::open(std::string_view path) {
  StoreResult result;
  auto dataset = std::unique_ptr<MappedDataset>(new MappedDataset());
  dataset->path_ = std::string(path);

  const int fd = ::open(dataset->path_.c_str(), O_RDONLY);
  if (fd < 0) {
    result.status = StoreStatus::open_failed;
    result.message = errno_message("open");
    return result;
  }
  dataset->fd_ = fd;

  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    result.status = StoreStatus::stat_failed;
    result.message = errno_message("fstat");
    return result;
  }
  if (st.st_size <= 0) {
    result.status = StoreStatus::empty_file;
    result.message = dataset->path_ + " is empty";
    return result;
  }
  const auto file_bytes = static_cast<std::uint64_t>(st.st_size);
  if (file_bytes < kHeaderBytes) {
    result.status = StoreStatus::too_small;
    result.message = dataset->path_ + " is smaller than a dataset header";
    return result;
  }

  // MAP_SHARED keeps one copy of the pages for every reader (and for the
  // writer that produced them): no private dirty copies, no double buffering.
  void* base = ::mmap(nullptr, static_cast<std::size_t>(file_bytes), PROT_READ, MAP_SHARED, fd, 0);
  if (base == MAP_FAILED) {
    result.status = StoreStatus::map_failed;
    result.message = errno_message("mmap");
    return result;
  }
  dataset->base_ = static_cast<const std::uint8_t*>(base);
  dataset->mapped_bytes_ = file_bytes;
  ::madvise(base, static_cast<std::size_t>(file_bytes), MADV_WILLNEED);
  ::madvise(base, static_cast<std::size_t>(file_bytes), MADV_SEQUENTIAL);

  StoreHeader header{};
  std::memcpy(&header, dataset->base_, sizeof(header));

  if (std::memcmp(header.magic, kMagic, sizeof(kMagic)) != 0) {
    result.status = StoreStatus::bad_magic;
    result.message = dataset->path_ + " is not a Xylovane dataset";
    return result;
  }
  if (header.format_version != kFormatVersion) {
    result.status = StoreStatus::bad_version;
    result.message = "dataset version " + std::to_string(header.format_version) +
                     " (engine expects " + std::to_string(kFormatVersion) + ")";
    return result;
  }
  if (header.endian_tag != kEndianTag) {
    result.status = StoreStatus::bad_endian;
    result.message = "dataset was written on a different endianness";
    return result;
  }
  {
    StoreHeader probe = header;
    probe.header_crc32c = 0;
    if (crc32c(&probe, sizeof(probe)) != header.header_crc32c) {
      result.status = StoreStatus::bad_header_crc;
      result.message = dataset->path_ + " has a damaged header";
      return result;
    }
  }
  if (header.column_count == 0 || header.column_count > kMaxColumns ||
      header.column_table_offset != kColumnTableOffset ||
      header.file_bytes > file_bytes ||
      header.column_table_bytes != header.column_count * sizeof(ColumnDesc) ||
      header.column_table_offset + header.column_table_bytes > header.file_bytes) {
    result.status = StoreStatus::bad_layout;
    result.message = dataset->path_ + " has an inconsistent layout";
    return result;
  }
  if (crc32c(dataset->base_ + header.column_table_offset,
             static_cast<std::size_t>(header.column_table_bytes)) != header.column_table_crc32c) {
    result.status = StoreStatus::bad_table_crc;
    result.message = dataset->path_ + " has a damaged column table";
    return result;
  }

  dataset->columns_.resize(header.column_count);
  std::memcpy(dataset->columns_.data(), dataset->base_ + header.column_table_offset,
              static_cast<std::size_t>(header.column_table_bytes));

  for (const ColumnDesc& desc : dataset->columns_) {
    const bool name_terminated =
        std::memchr(desc.name, '\0', kColumnNameCapacity) != nullptr && desc.name[0] != '\0';
    const ColumnKind kind = static_cast<ColumnKind>(desc.kind);
    if (!name_terminated || !is_valid_kind(kind) ||
        desc.elem_size != element_size(kind) || desc.stride != desc.elem_size ||
        desc.count != header.row_count || desc.offset % kColumnAlign != 0 ||
        desc.offset < header.data_offset ||
        mul_overflows(desc.count, desc.elem_size) ||
        desc.offset > header.file_bytes ||
        desc.count * desc.elem_size > header.file_bytes - desc.offset) {
      result.status = StoreStatus::bad_column;
      result.message = dataset->path_ + " has a malformed column descriptor";
      return result;
    }
  }

  dataset->header_ = header;
  result.dataset = std::move(dataset);
  return result;
}

std::int32_t MappedDataset::find(std::string_view name) const noexcept {
  for (std::size_t i = 0; i < columns_.size(); ++i) {
    if (name == std::string_view(columns_[i].name)) return static_cast<std::int32_t>(i);
  }
  return -1;
}

std::int32_t MappedDataset::find_role(ColumnRole role, std::uint32_t nth) const noexcept {
  for (std::size_t i = 0; i < columns_.size(); ++i) {
    if (columns_[i].role == static_cast<std::uint8_t>(role)) {
      if (nth == 0) return static_cast<std::int32_t>(i);
      --nth;
    }
  }
  return -1;
}

const void* MappedDataset::column_data(std::uint32_t index) const noexcept {
  if (base_ == nullptr || index >= columns_.size()) return nullptr;
  return base_ + columns_[index].offset;
}

std::uint64_t MappedDataset::column_bytes(std::uint32_t index) const noexcept {
  if (index >= columns_.size()) return 0;
  return columns_[index].count * columns_[index].elem_size;
}

bool MappedDataset::verify_checksums(std::string* error) const {
  if (base_ == nullptr) {
    if (error != nullptr) *error = "dataset is not mapped";
    return false;
  }
  for (std::size_t i = 0; i < columns_.size(); ++i) {
    const ColumnDesc& desc = columns_[i];
    if ((desc.flags & kColumnFlagDataCrc) == 0) continue;
    const std::uint32_t actual =
        crc32c(column_data(static_cast<std::uint32_t>(i)),
               static_cast<std::size_t>(desc.count * desc.elem_size));
    if (actual != desc.data_crc32c) {
      if (error != nullptr) *error = std::string("column '") + desc.name + "' checksum mismatch";
      return false;
    }
  }
  return true;
}

bool MappedDataset::advise(Advice advice) const noexcept {
  if (base_ == nullptr) return false;
  int hint = MADV_NORMAL;
  switch (advice) {
    case Advice::sequential: hint = MADV_SEQUENTIAL; break;
    case Advice::random: hint = MADV_RANDOM; break;
    case Advice::willneed: hint = MADV_WILLNEED; break;
  }
  return ::madvise(const_cast<std::uint8_t*>(base_), static_cast<std::size_t>(mapped_bytes_),
                   hint) == 0;
}

}  // namespace xylovane
