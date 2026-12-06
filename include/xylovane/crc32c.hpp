// CRC32C (Castagnoli) over raw bytes.
//
// Used for header, column-table and per-column integrity. On Apple Silicon the
// ARMv8 CRC extension computes 8 bytes per instruction; the software slicing
// path is only a fallback for hosts without it.
#pragma once

#include <cstddef>
#include <cstdint>

namespace xylovane {

// Streaming-friendly: pass the previous return value as `seed`.
// crc32c(nullptr, 0) == 0 and crc32c("123456789", 9) == 0xE3069283.
std::uint32_t crc32c(const void* data, std::size_t bytes, std::uint32_t seed = 0) noexcept;

}  // namespace xylovane
