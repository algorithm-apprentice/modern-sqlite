#ifndef MODERN_SQLITE_SRC_VM_VM_RECORD_FAST_HPP_
#define MODERN_SQLITE_SRC_VM_VM_RECORD_FAST_HPP_

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "../format/record_codec_internal.hpp"
#include "vm_internal.hpp"

namespace modern_sqlite::vm_detail {

enum class FastBuildRecordStatus : std::uint8_t {
  Built,
  Fallback,
  NotNullViolation,
  TooLarge,
};

inline void CopySmallRecordBytes(std::byte* dst, const void* src, std::size_t n) noexcept {
  const auto* s = static_cast<const std::byte*>(src);
  if (n <= 3U) {
    dst[0] = s[0];
    dst[n >> 1U] = s[n >> 1U];
    dst[n - 1U] = s[n - 1U];
    return;
  }
  if (n <= 8U) {
    std::uint32_t lo = 0U;
    std::uint32_t hi = 0U;
    std::memcpy(&lo, s, 4U);
    std::memcpy(&hi, s + (n - 4U), 4U);
    std::memcpy(dst, &lo, 4U);
    std::memcpy(dst + (n - 4U), &hi, 4U);
    return;
  }
  if (n <= 16U) {
    std::uint64_t lo = 0U;
    std::uint64_t hi = 0U;
    std::memcpy(&lo, s, 8U);
    std::memcpy(&hi, s + (n - 8U), 8U);
    std::memcpy(dst, &lo, 8U);
    std::memcpy(dst + (n - 8U), &hi, 8U);
    return;
  }
  std::memcpy(dst, s, n);
}

[[nodiscard]] inline FastBuildRecordStatus TryBuildSmallTableRecord(
    const WriteCursorDescriptor& desc, const SqlValue* base_regs,
    TableRecordAffinityMode affinity_mode, bool allow_format4_ints, std::size_t max_value_bytes,
    ByteBuffer& build_buffer, SqlValue& output_reg) noexcept {
  constexpr std::size_t kSmallBuildBuffer = 1024U;
  constexpr std::size_t kMaxFastColumns = 16U;
  constexpr std::size_t kMaxFastInlineBytes = 57U;
  static_assert(1U + kMaxFastColumns + (kMaxFastColumns * kMaxFastInlineBytes) <=
                kSmallBuildBuffer);
  const std::size_t col_count = desc.columns.size();
  const MutableByteView mbv = build_buffer.mutable_view();
  if (col_count == 0U || col_count > kMaxFastColumns || mbv.size() < kSmallBuildBuffer)
      [[unlikely]] {
    return FastBuildRecordStatus::Fallback;
  }
  const WriteColumnDescriptor* const cols = desc.columns.data();
  const bool apply_affinity = affinity_mode == TableRecordAffinityMode::ApplyColumnAffinity;
  std::byte* const dst = mbv.data();
  const std::size_t header_size = 1U + col_count;
  dst[0] = static_cast<std::byte>(header_size);
  std::size_t pos = header_size;
  for (std::size_t ci = 0U; ci < col_count; ++ci) {
    const WriteColumnDescriptor& column = cols[ci];
    if (column.is_virtual) [[unlikely]] {
      return FastBuildRecordStatus::Fallback;
    }
    if (column.rowid_alias) {
      dst[1U + ci] = std::byte{0};
      continue;
    }
    const SqlValue& src = base_regs[ci];
    const SqlValueType src_type = src.type();
    if (apply_affinity && src_type != SqlValueType::Null && src_type != SqlValueType::Blob &&
        column.affinity != TypeAffinity::None && column.affinity != TypeAffinity::Blob &&
        !(src_type == SqlValueType::Integer &&
          (column.affinity == TypeAffinity::Integer || column.affinity == TypeAffinity::Numeric)) &&
        !(src_type == SqlValueType::Text && column.affinity == TypeAffinity::Text)) [[unlikely]] {
      return FastBuildRecordStatus::Fallback;
    }
    if (column.not_null && src_type == SqlValueType::Null) [[unlikely]] {
      return FastBuildRecordStatus::NotNullViolation;
    }
    switch (src_type) {
      case SqlValueType::Null:
        dst[1U + ci] = std::byte{0};
        break;
      case SqlValueType::Integer: {
        const std::int64_t v = SqlValueAccess::Integer(src);
        const RecordIntSpec spec = SelectRecordIntSpec(v, allow_format4_ints);
        dst[1U + ci] = static_cast<std::byte>(spec.serial_type);
        if (spec.byte_len != 0U) {
          EncodeRecordSignedInt(dst + pos, v, spec.byte_len);
          pos += spec.byte_len;
        }
        break;
      }
      case SqlValueType::Real: {
        const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::Real(src));
        const std::uint64_t be =
            std::endian::native == std::endian::little ? std::byteswap(bits) : bits;
        dst[1U + ci] = std::byte{7};
        std::memcpy(dst + pos, &be, 8U);
        pos += 8U;
        break;
      }
      case SqlValueType::Text: {
        const std::string_view sv = SqlValueAccess::Text(src).bytes();
        const std::size_t len = sv.size();
        if (len > kMaxFastInlineBytes) [[unlikely]] {
          return FastBuildRecordStatus::Fallback;
        }
        dst[1U + ci] = static_cast<std::byte>(13U + (len * 2U));
        if (len != 0U) {
          CopySmallRecordBytes(dst + pos, sv.data(), len);
          pos += len;
        }
        break;
      }
      case SqlValueType::Blob: {
        const ByteView bv = SqlValueAccess::Blob(src);
        const std::size_t len = bv.size();
        if (len > kMaxFastInlineBytes) [[unlikely]] {
          return FastBuildRecordStatus::Fallback;
        }
        dst[1U + ci] = static_cast<std::byte>(12U + (len * 2U));
        if (len != 0U) {
          CopySmallRecordBytes(dst + pos, bv.data(), len);
          pos += len;
        }
        break;
      }
    }
  }
  if (pos > max_value_bytes) [[unlikely]] {
    return FastBuildRecordStatus::TooLarge;
  }
  SqlValueAccess::BorrowStableBlob(output_reg, ByteView{dst, pos});
  return FastBuildRecordStatus::Built;
}

[[nodiscard]] inline bool TryReadInlineInt64Field0(ByteView row, bool allow_format4_ints,
                                                   std::int64_t& out) noexcept {
  const std::size_t n = row.size();
  if (n < 2U) [[unlikely]] {
    return false;
  }
  const std::byte* const p = row.data();
  const std::size_t hdr = std::to_integer<std::uint8_t>(p[0]);
  if (hdr < 2U || hdr >= 0x80U || hdr > n) [[unlikely]] {
    return false;
  }
  const std::uint32_t st = std::to_integer<std::uint8_t>(p[1]);
  if (st >= 1U && st <= 6U) [[likely]] {
    const std::size_t sz = st <= 4U ? st : static_cast<std::size_t>((st - 2U) << 1U);
    if (hdr == 2U) {
      if (2U + sz != n) [[unlikely]] {
        return false;
      }
    } else if (hdr == 3U) {
      const std::uint32_t st1 = std::to_integer<std::uint8_t>(p[2]);
      if (st1 >= 1U && st1 <= 6U) {
        const std::size_t sz1 = st1 <= 4U ? st1 : static_cast<std::size_t>((st1 - 2U) << 1U);
        if (3U + sz + sz1 != n) [[unlikely]] {
          return false;
        }
      } else if (3U + sz > n) [[unlikely]] {
        return false;
      }
    } else if (hdr + sz > n) [[unlikely]] {
      return false;
    }
    out = DecodeRecordSignedIntFast(ByteView{p + hdr, n - hdr}, static_cast<std::uint8_t>(st));
    return true;
  }
  if (allow_format4_ints && (st == 8U || st == 9U)) {
    if (hdr == 2U && n != 2U) [[unlikely]] {
      return false;
    }
    out = static_cast<std::int64_t>(st - 8U);
    return true;
  }
  return false;
}

enum class FastReadFieldStatus : std::uint8_t {
  Handled,
  Fallback,
  Error,
};

[[nodiscard]] inline FastReadFieldStatus TryReadFastLocalRecordField(
    RuntimeCursor& rt, std::uint32_t record_field, std::uint32_t column_cache_counter,
    bool allow_format4_ints, std::size_t max_value_bytes, SqlValue& dst,
    std::optional<Error>& error_out) {
  const bool already_reset =
      rt.fast_columns_ready || (rt.column_cache_status == column_cache_counter);
  const bool use_inline = !already_reset && record_field <= 3U;
  const FastRecordScalar col =
      use_inline ? TryReadInlineRecordField(rt.row_bytes, record_field, allow_format4_ints)
                 : rt.columns.TryReadLocalScalar(rt.row_bytes, record_field, already_reset,
                                                 allow_format4_ints);
  if (col.kind == FastRecordScalarKind::Fallback) {
    return FastReadFieldStatus::Fallback;
  }
  if (!use_inline) {
    rt.fast_columns_ready = true;
  }
  switch (col.kind) {
    case FastRecordScalarKind::Integer:
      SqlValueAccess::SetInteger(dst, col.integer_value);
      return FastReadFieldStatus::Handled;
    case FastRecordScalarKind::Null:
      SqlValueAccess::SetNull(dst);
      return FastReadFieldStatus::Handled;
    case FastRecordScalarKind::Real:
      SqlValueAccess::SetReal(dst, col.real_value);
      return FastReadFieldStatus::Handled;
    case FastRecordScalarKind::Text:
    case FastRecordScalarKind::Blob: {
      if (col.bytes_value.size() > max_value_bytes) {
        return FastReadFieldStatus::Fallback;
      }
      Status copied =
          col.kind == FastRecordScalarKind::Text
              ? SqlValueAccess::CopyText(
                    dst,
                    Utf8View{std::string_view{reinterpret_cast<const char*>(col.bytes_value.data()),
                                              col.bytes_value.size()}})
              : SqlValueAccess::CopyBlob(dst, col.bytes_value);
      if (!copied.has_value()) {
        error_out.emplace(std::move(copied.error()));
        return FastReadFieldStatus::Error;
      }
      return FastReadFieldStatus::Handled;
    }
    case FastRecordScalarKind::Missing:
    case FastRecordScalarKind::Fallback:
      return FastReadFieldStatus::Fallback;
  }
  return FastReadFieldStatus::Fallback;
}

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_RECORD_FAST_HPP_
