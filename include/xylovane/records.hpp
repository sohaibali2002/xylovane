// Record schemas for the two dataset kinds the engine ingests.
//
// Both are stored as pure SoA: one column per field, each column a contiguous
// run of primitives. The structs below are the logical record shape used by
// strategies and by tests; nothing on disk is ever laid out this way.
#pragma once

#include <array>
#include <cstdint>

#include "xylovane/binary_format.hpp"

namespace xylovane {

inline constexpr std::size_t kBarColumns = 6;
inline constexpr std::size_t kTickColumns = 6;

enum class BarColumn : std::uint32_t {
  ts_ns = 0,
  open = 1,
  high = 2,
  low = 3,
  close = 4,
  volume = 5,
};

enum class TickColumn : std::uint32_t {
  ts_ns = 0,
  price = 1,
  size = 2,
  side = 3,
  type = 4,
  seq = 5,
};

struct Bar {
  std::int64_t ts_ns;
  double open;
  double high;
  double low;
  double close;
  double volume;
};

struct Tick {
  std::int64_t ts_ns;
  double price;
  double size;
  std::int8_t side;   // -1 sell aggressor, +1 buy aggressor
  std::uint8_t type;  // 0 trade, 1 quote
  std::uint32_t seq;
};

static_assert(sizeof(Bar) == 48, "Bar record shape is part of the public contract");
static_assert(sizeof(Tick) == 32, "Tick record shape is part of the public contract");

inline constexpr std::array<ColumnSpec, kBarColumns> kBarSchema{{
    {"ts_ns", ColumnKind::i64, ColumnRole::timestamp},
    {"open", ColumnKind::f64, ColumnRole::price},
    {"high", ColumnKind::f64, ColumnRole::price},
    {"low", ColumnKind::f64, ColumnRole::price},
    {"close", ColumnKind::f64, ColumnRole::price},
    {"volume", ColumnKind::f64, ColumnRole::volume},
}};

inline constexpr std::array<ColumnSpec, kTickColumns> kTickSchema{{
    {"ts_ns", ColumnKind::i64, ColumnRole::timestamp},
    {"price", ColumnKind::f64, ColumnRole::price},
    {"size", ColumnKind::f64, ColumnRole::volume},
    {"side", ColumnKind::i8, ColumnRole::side},
    {"type", ColumnKind::u8, ColumnRole::flag},
    {"seq", ColumnKind::u32, ColumnRole::seq},
}};

// Bytes of raw column payload per bar / tick (what a scan actually touches).
inline constexpr std::size_t kBarRecordBytes = 8 * 6;
inline constexpr std::size_t kTickRecordBytes = 8 + 8 + 8 + 1 + 1 + 4;

}  // namespace xylovane
