// CRC32C: hardware path on ARMv8 (Apple Silicon) and SSE4.2, slicing-by-8
// software fallback everywhere else.
#include "xylovane/crc32c.hpp"

#include <array>
#include <cstring>

#include "xylovane/platform.hpp"

#if XYLOVANE_HAS_ARM_CRC32
#  include <arm_acle.h>
#endif
#if XYLOVANE_HAS_X86_CRC32
#  include <immintrin.h>
#endif

namespace xylovane {
namespace {

constexpr std::uint32_t kReflectedPoly = 0x82F63B78u;

constexpr std::array<std::array<std::uint32_t, 256>, 8> make_tables() {
  std::array<std::array<std::uint32_t, 256>, 8> tables{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 1u) ? (crc >> 1) ^ kReflectedPoly : (crc >> 1);
    }
    tables[0][i] = crc;
  }
  for (std::uint32_t i = 0; i < 256; ++i) {
    for (std::size_t slice = 1; slice < tables.size(); ++slice) {
      const std::uint32_t prev = tables[slice - 1][i];
      tables[slice][i] = (prev >> 8) ^ tables[0][prev & 0xFFu];
    }
  }
  return tables;
}

constexpr auto kTables = make_tables();

// Kept compiled on every target: it is the reference the hardware path is
// checked against in tests, and the fallback where no CRC extension exists.
[[maybe_unused, nodiscard]] std::uint32_t crc32c_software(const std::uint8_t* data,
                                                          std::size_t bytes,
                                                          std::uint32_t crc) noexcept {
  crc = ~crc;
  while (bytes >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    const std::uint32_t lo = crc ^ static_cast<std::uint32_t>(word);
    const std::uint32_t hi = static_cast<std::uint32_t>(word >> 32);
    crc = kTables[7][lo & 0xFFu] ^ kTables[6][(lo >> 8) & 0xFFu] ^
          kTables[5][(lo >> 16) & 0xFFu] ^ kTables[4][(lo >> 24) & 0xFFu] ^
          kTables[3][hi & 0xFFu] ^ kTables[2][(hi >> 8) & 0xFFu] ^
          kTables[1][(hi >> 16) & 0xFFu] ^ kTables[0][(hi >> 24) & 0xFFu];
    data += 8;
    bytes -= 8;
  }
  while (bytes-- > 0) {
    crc = (crc >> 8) ^ kTables[0][(crc ^ *data++) & 0xFFu];
  }
  return ~crc;
}

#if XYLOVANE_HAS_ARM_CRC32
[[nodiscard]] std::uint32_t crc32c_arm(const std::uint8_t* data, std::size_t bytes,
                                       std::uint32_t crc) noexcept {
  crc = ~crc;
  while (bytes >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    crc = __crc32cd(crc, word);
    data += 8;
    bytes -= 8;
  }
  while (bytes-- > 0) {
    crc = __crc32cb(crc, *data++);
  }
  return ~crc;
}
#endif

#if XYLOVANE_HAS_X86_CRC32
[[nodiscard]] std::uint32_t crc32c_x86(const std::uint8_t* data, std::size_t bytes,
                                       std::uint32_t crc) noexcept {
  crc = ~crc;
  while (bytes >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, word));
    data += 8;
    bytes -= 8;
  }
  while (bytes-- > 0) {
    crc = _mm_crc32_u8(crc, *data++);
  }
  return ~crc;
}
#endif

}  // namespace

std::uint32_t crc32c(const void* data, std::size_t bytes, std::uint32_t seed) noexcept {
  if (data == nullptr || bytes == 0) return seed;
  const auto* p = static_cast<const std::uint8_t*>(data);
#if XYLOVANE_HAS_ARM_CRC32
  return crc32c_arm(p, bytes, seed);
#elif XYLOVANE_HAS_X86_CRC32
  return crc32c_x86(p, bytes, seed);
#else
  return crc32c_software(p, bytes, seed);
#endif
}

}  // namespace xylovane
