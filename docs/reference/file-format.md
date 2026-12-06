# Dataset file format (version 1)

A dataset is a single file. It is little-endian, position-independent (no
pointers, no per-record headers) and laid out so that every column starts on a
64-byte boundary. This page describes exactly the bytes that
`xylovane::DatasetFileWriter` writes and `xylovane::MappedDataset` accepts.

```
offset 0                 header, 128 bytes, 64-byte aligned
offset 128               column table, 64 bytes per column, up to 64 columns
offset 128 + 64·N        data area: column 0, column 1, … back to back
```

`N` is the column count. The data area starts at the first 64-byte boundary at
or after the end of the column table; with `N = 6` that is offset `512`.

## Header (128 bytes)

| Field | Type | Notes |
|---|---|---|
| `magic[8]` | `char[8]` | `XYLOVANE` |
| `format_version` | `u32` | `1` |
| `endian_tag` | `u32` | `0x01020304`; a reader that sees `0x04030201` refuses the file |
| `column_count` | `u32` | `1 … 64` |
| `flags` | `u32` | bit 0: column CRCs were computed |
| `row_count` | `u64` | rows per column; every column has this many elements |
| `column_table_offset` | `u64` | always `128` |
| `column_table_bytes` | `u64` | `column_count × 64` |
| `data_offset` | `u64` | start of the data area |
| `data_bytes` | `u64` | bytes from `data_offset` to `file_bytes` |
| `file_bytes` | `u64` | total mapped size |
| `created_unix_ns` | `u64` | wall clock at commit time |
| `column_table_crc32c` | `u32` | CRC32C over the column table bytes |
| `header_crc32c` | `u32` | CRC32C over the 128 header bytes with this field zeroed |
| `reserved[5]` | `u64[5]` | zero |

`sizeof(StoreHeader) == 128` is a `static_assert`, not a convention.

## Column descriptor (64 bytes each)

| Field | Type | Notes |
|---|---|---|
| `name[24]` | `char[24]` | NUL-terminated; validated on open |
| `kind` | `u8` | see table below |
| `role` | `u8` | `other 0`, `timestamp 1`, `price 2`, `volume 3`, `side 4`, `flag 5`, `seq 6` |
| `flags` | `u16` | bit 0: `data_crc32c` is valid |
| `elem_size` | `u32` | bytes per element |
| `offset` | `u64` | absolute, 64-byte aligned |
| `count` | `u64` | equals `header.row_count` |
| `stride` | `u64` | bytes between elements; equals `elem_size` (SoA only) |
| `data_crc32c` | `u32` | CRC32C over `count × elem_size` bytes |
| `reserved` | `u32` | zero |

`kind` values: `f64 0`, `f32 1`, `i64 2`, `i32 3`, `u64 4`, `u32 5`, `u16 6`,
`i16 7`, `u8 8`, `i8 9`.

## Column kinds in the two generated schemas

Bars: `ts_ns` (`i64`, `timestamp`), `open`, `high`, `low`, `close` (`f64`,
`price`), `volume` (`f64`, `volume`). Ticks: `ts_ns` (`i64`, `timestamp`),
`price` (`f64`, `price`), `size` (`f64`, `volume`), `side` (`i8`, `side`),
`type` (`u8`, `flag`), `seq` (`u32`, `seq`) — six columns each, matching the
`xylovane::Bar` (48 bytes) and `xylovane::Tick` (32 bytes) logical records.
Both schemas are defined once in `include/xylovane/records.hpp` as
`kBarSchema` and `kTickSchema`.

## Write path

1. `DatasetFileWriter::create()` sizes a temp file `<path>.tmp.<pid>.<n>` in the
   **same directory** (so the rename stays on one filesystem), `ftruncate`s it to
   its final size and maps it writable.
2. The caller fills columns in place through `column<T>(i)` spans.
3. `commit()` writes the column table, sets the header fields, computes the
   CRCs (when `compute_checksums` was requested), `msync`s the mapping and
   `rename`s the temp file onto the target path.

An interrupted write therefore leaves the previous dataset intact; only the
`*.tmp.*` file is garbage.

## Read path and validation

`MappedDataset::open()` maps read-only, then rejects the file unless all of the
following hold:

- size is at least the header, magic matches, `format_version == 1`, endian tag
  matches;
- `header_crc32c` matches, `column_count` is in `1 … 64`,
  `column_table_offset == 128`, `file_bytes` does not exceed the file;
- `column_table_crc32c` matches, and every descriptor has a terminated name, an
  offset inside the data area that is 64-byte aligned, `stride == elem_size`,
  `count == row_count`, and bytes that fit within `file_bytes`.

`verify_checksums()` is separate: it streams every column and compares
`data_crc32c`. Call it after mapping if you need to trust the payload rather
than just the metadata.
