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

[[nodiscard]] inline FastBuildRecordStatus TryBuildSmallTableRecord(
    const WriteCursorDescriptor& desc, const SqlValue* base_regs,
    TableRecordAffinityMode affinity_mode, bool allow_format4_ints, std::size_t max_value_bytes,
    ByteBuffer& build_buffer, SqlValue& output_reg) noexcept {
  constexpr std::size_t kSmallBuildBuffer = 1024U;
  constexpr std::size_t kMaxFastColumns = 16U;
  const std::size_t col_count = desc.columns.size();
  if (col_count == 0U || col_count > kMaxFastColumns ||
      build_buffer.size().value() < kSmallBuildBuffer) {
    return FastBuildRecordStatus::Fallback;
  }
  const bool apply_affinity = affinity_mode == TableRecordAffinityMode::ApplyColumnAffinity;
  std::byte* const dst = build_buffer.mutable_view().data();
  const std::size_t header_size = 1U + col_count;
  dst[0] = static_cast<std::byte>(header_size);
  std::size_t pos = header_size;
  for (std::size_t ci = 0U; ci < col_count; ++ci) {
    const WriteColumnDescriptor& column = desc.columns[ci];
    if (column.is_virtual) {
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
        !(src_type == SqlValueType::Text && column.affinity == TypeAffinity::Text)) {
      return FastBuildRecordStatus::Fallback;
    }
    if (column.not_null && src_type == SqlValueType::Null) {
      return FastBuildRecordStatus::NotNullViolation;
    }
    switch (src_type) {
      case SqlValueType::Null:
        dst[1U + ci] = std::byte{0};
        break;
      case SqlValueType::Integer: {
        const std::int64_t v = SqlValueAccess::Integer(src);
        const RecordIntSpec spec = SelectRecordIntSpec(v, allow_format4_ints);
        if (pos + spec.byte_len > kSmallBuildBuffer) {
          return FastBuildRecordStatus::Fallback;
        }
        dst[1U + ci] = static_cast<std::byte>(spec.serial_type);
        EncodeRecordSignedInt(dst + pos, v, spec.byte_len);
        pos += spec.byte_len;
        break;
      }
      case SqlValueType::Real: {
        if (pos + 8U > kSmallBuildBuffer) {
          return FastBuildRecordStatus::Fallback;
        }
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
        if (sv.size() > 57U || pos + sv.size() > kSmallBuildBuffer) {
          return FastBuildRecordStatus::Fallback;
        }
        dst[1U + ci] = static_cast<std::byte>(13U + (sv.size() * 2U));
        if (!sv.empty()) {
          SqlValueAccess::CopyInlineSmallBytes(reinterpret_cast<char*>(dst + pos), sv.data(),
                                               sv.size());
          pos += sv.size();
        }
        break;
      }
      case SqlValueType::Blob: {
        const ByteView bv = SqlValueAccess::Blob(src);
        if (bv.size() > 57U || pos + bv.size() > kSmallBuildBuffer) {
          return FastBuildRecordStatus::Fallback;
        }
        dst[1U + ci] = static_cast<std::byte>(12U + (bv.size() * 2U));
        if (!bv.empty()) {
          SqlValueAccess::CopyInlineSmallBytes(reinterpret_cast<char*>(dst + pos), bv.data(),
                                               bv.size());
          pos += bv.size();
        }
        break;
      }
    }
  }
  if (pos > max_value_bytes) {
    return FastBuildRecordStatus::TooLarge;
  }
  SqlValueAccess::BorrowStableBlob(output_reg, build_buffer.view().first(pos));
  return FastBuildRecordStatus::Built;
}

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_RECORD_FAST_HPP_
