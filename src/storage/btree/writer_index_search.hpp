#ifndef MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_
#define MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_

#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>

#include "../../runtime/sql_value_access.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"
#include "writer_core.hpp"

namespace modern_sqlite::btree_internal {

[[nodiscard]] inline ByteView TryEncodeIndexRecordStackSlow(
    std::span<const SqlValue> values, bool allow_const, std::array<std::byte, 256>& buf) noexcept {
  const std::size_t n = values.size();
  std::array<std::uint64_t, 16> serial_types;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint8_t, 16> st_vlens;       // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint8_t, 16> int_lens;       // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t total_st_bytes = 0U;
  std::size_t total_body_bytes = 0U;
  for (std::size_t i = 0U; i < n; ++i) {
    const SqlValue& v = values[i];
    std::uint64_t st = 0U;
    std::size_t body = 0U;
    switch (v.type()) {
      case SqlValueType::Null:
        st = 0U;
        body = 0U;
        break;
      case SqlValueType::Integer: {
        const RecordIntSpec spec = SelectRecordIntSpec(v.integer_value().value_or(0), allow_const);
        st = spec.serial_type;
        body = spec.byte_len;
        int_lens[i] = spec.byte_len;
        break;
      }
      case SqlValueType::Real: {
        const double d = v.real_value().value_or(0.0);
        if (std::isnan(d)) {
          st = 0U;
          body = 0U;
        } else {
          st = 7U;
          body = 8U;
        }
        break;
      }
      case SqlValueType::Text: {
        const auto tv = v.text_value();
        if (!tv.has_value()) {
          return {};
        }
        const std::size_t len = tv->bytes().size();
        if (len > 240U) {
          return {};
        }
        st = 13U + (2U * len);
        body = len;
        break;
      }
      case SqlValueType::Blob: {
        const auto bv = v.blob_value();
        if (!bv.has_value()) {
          return {};
        }
        const std::size_t len = bv->size();
        if (len > 240U) {
          return {};
        }
        st = 12U + (2U * len);
        body = len;
        break;
      }
    }
    const std::uint8_t vlen = st < 0x80U ? 1U : (st < 0x4000U ? 2U : 0U);
    if (vlen == 0U) {
      return {};
    }
    serial_types[i] = st;
    st_vlens[i] = vlen;
    total_st_bytes += vlen;
    total_body_bytes += body;
  }
  const std::size_t hdr_vlen = (total_st_bytes + 1U) < 0x80U ? 1U : 2U;
  const std::size_t hdr_len = hdr_vlen + total_st_bytes;
  const std::size_t total_size = hdr_len + total_body_bytes;
  if (total_size > buf.size()) {
    return {};
  }
  std::size_t pos = 0U;
  if (hdr_vlen == 1U) {
    buf[pos++] = static_cast<std::byte>(hdr_len);
  } else {
    buf[pos++] = static_cast<std::byte>(0x80U | ((hdr_len >> 7U) & 0x7FU));
    buf[pos++] = static_cast<std::byte>(hdr_len & 0x7FU);
  }
  for (std::size_t i = 0U; i < n; ++i) {
    const std::uint64_t st = serial_types[i];
    if (st_vlens[i] == 1U) {
      buf[pos++] = static_cast<std::byte>(st);
    } else {
      buf[pos++] = static_cast<std::byte>(0x80U | ((st >> 7U) & 0x7FU));
      buf[pos++] = static_cast<std::byte>(st & 0x7FU);
    }
  }
  for (std::size_t i = 0U; i < n; ++i) {
    const SqlValue& v = values[i];
    switch (v.type()) {
      case SqlValueType::Null:
        break;
      case SqlValueType::Integer:
        EncodeRecordSignedInt(buf.data() + pos, v.integer_value().value_or(0), int_lens[i]);
        pos += int_lens[i];
        break;
      case SqlValueType::Real: {
        const double d = v.real_value().value_or(0.0);
        if (!std::isnan(d)) {
          StoreBigEndian<std::uint64_t>(MutableByteView{buf}.subspan(pos, 8U).first<8U>(),
                                        std::bit_cast<std::uint64_t>(d));
          pos += 8U;
        }
        break;
      }
      case SqlValueType::Text: {
        const auto tv = v.text_value();
        if (!tv.has_value()) {
          return {};
        }
        const std::string_view sv = tv->bytes();
        if (!sv.empty()) {
          std::memcpy(buf.data() + pos, sv.data(), sv.size());
          pos += sv.size();
        }
        break;
      }
      case SqlValueType::Blob: {
        const auto bv_opt = v.blob_value();
        if (!bv_opt.has_value()) {
          return {};
        }
        const ByteView bv = *bv_opt;
        if (!bv.empty()) {
          std::memcpy(buf.data() + pos, bv.data(), bv.size());
          pos += bv.size();
        }
        break;
      }
    }
  }
  return ByteView{buf.data(), total_size};
}

[[nodiscard]] inline ByteView TryEncodeIndexRecordStack(std::span<const SqlValue> values,
                                                        bool allow_const,
                                                        std::array<std::byte, 256>& buf) noexcept {
  const std::size_t n = values.size();
  if (n == 0U || n > 16U) {
    return {};
  }
  const SqlValue* const vp = values.data();
  if (n == 2U && vp[1].type() == SqlValueType::Integer) [[likely]] {
    const SqlValue& v0 = vp[0];
    const SqlValueType t0 = v0.type();
    const std::int64_t i1 = SqlValueAccess::Integer(vp[1]);
    const RecordIntSpec s1 = SelectRecordIntSpec(i1, allow_const);
    if (t0 == SqlValueType::Integer) {
      const std::int64_t i0 = SqlValueAccess::Integer(v0);
      const RecordIntSpec s0 = SelectRecordIntSpec(i0, allow_const);
      std::byte* const dst = buf.data();
      dst[0] = std::byte{3};
      dst[1] = static_cast<std::byte>(s0.serial_type);
      dst[2] = static_cast<std::byte>(s1.serial_type);
      EncodeRecordSignedInt(dst + 3U, i0, s0.byte_len);
      EncodeRecordSignedInt(dst + 3U + s0.byte_len, i1, s1.byte_len);
      return ByteView{dst, 3U + s0.byte_len + s1.byte_len};
    }
    if (t0 == SqlValueType::Text) {
      const std::string_view sv = SqlValueAccess::Text(v0).bytes();
      const std::size_t len = sv.size();
      if (len <= 57U) [[likely]] {
        std::byte* const dst = buf.data();
        dst[0] = std::byte{3};
        dst[1] = static_cast<std::byte>(13U + (2U * len));
        dst[2] = static_cast<std::byte>(s1.serial_type);
        if (len != 0U) {
          CopySmallCellBytes(dst + 3U, reinterpret_cast<const std::byte*>(sv.data()), len);
        }
        EncodeRecordSignedInt(dst + 3U + len, i1, s1.byte_len);
        return ByteView{dst, 3U + len + s1.byte_len};
      }
    }
  }
  return TryEncodeIndexRecordStackSlow(values, allow_const, buf);
}

[[nodiscard]] inline bool TryCountLocalRecordFields(ByteView payload,
                                                    std::size_t& count_out) noexcept {
  const std::size_t payload_size = payload.size();
  if (payload_size == 0U) {
    return false;
  }
  const std::byte* const p = payload.data();
  const auto hdr_b0 = std::to_integer<std::uint8_t>(p[0]);
  if (hdr_b0 >= 0x80U || hdr_b0 < 1U || hdr_b0 > payload_size) {
    return false;
  }
  std::size_t pos = 1U;
  std::size_t count = 0U;
  while (pos < hdr_b0) {
    const auto b = std::to_integer<std::uint8_t>(p[pos]);
    if (b < 0x80U) {
      ++pos;
    } else {
      auto decoded = DecodeSqliteVarint(ByteView{p + pos, hdr_b0 - pos});
      if (!decoded.has_value()) {
        return false;
      }
      pos += decoded->bytes_consumed.value();
    }
    ++count;
  }
  count_out = count;
  return true;
}

[[nodiscard]] inline std::uint64_t LoadBe8TextWord(std::string_view s, std::size_t off) noexcept {
  if (off >= s.size()) {
    return 0U;
  }
  const std::size_t rem = s.size() - off;
  const char* const p = s.data() + off;
  if (rem >= 8U) {
    std::uint64_t w = 0U;
    std::memcpy(&w, p, 8U);
    if constexpr (std::endian::native == std::endian::little) {
      w = std::byteswap(w);
    }
    return w;
  }
  std::uint64_t w = 0U;
  std::size_t pos = 0U;
  if (rem >= 4U) {
    std::uint32_t v4 = 0U;
    std::memcpy(&v4, p, 4U);
    if constexpr (std::endian::native == std::endian::little) {
      v4 = std::byteswap(v4);
    }
    w = static_cast<std::uint64_t>(v4) << 32U;
    pos = 4U;
  }
  if (rem - pos >= 2U) {
    std::uint16_t v2 = 0U;
    std::memcpy(&v2, p + pos, 2U);
    if constexpr (std::endian::native == std::endian::little) {
      v2 = std::byteswap(v2);
    }
    w |= static_cast<std::uint64_t>(v2) << ((6U - pos) * 8U);
    pos += 2U;
  }
  if (pos < rem) {
    w |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(p[pos])) << ((7U - pos) * 8U);
  }
  return w;
}

struct PreparedIndexKey {
  enum class Kind : std::uint8_t { Generic, OneInt64, TwoInt64, TextBinary };
  Kind kind = Kind::Generic;
  bool allow_const = false;
  bool desc0 = false;
  bool desc1 = false;
  bool desc2 = false;
  bool has_second_int64 = false;
  bool has_third_int64 = false;
  int prefix_bias = 0;
  std::int64_t target0 = 0;
  std::int64_t target1 = 0;
  std::int64_t target2 = 0;
  std::string_view text{};
  std::uint64_t text_w0 = 0U;
  std::uint64_t text_w1 = 0U;
};

[[nodiscard]] inline std::uint64_t PreparedTextWordAt(const PreparedIndexKey& pk,
                                                      std::size_t off) noexcept {
  if (off == 0U) {
    return pk.text_w0;
  }
  if (off < 8U) [[likely]] {
    const std::size_t sh = off * 8U;
    if (pk.text.size() <= 8U) [[likely]] {
      return pk.text_w0 << sh;
    }
    return (pk.text_w0 << sh) | (pk.text_w1 >> (64U - sh));
  }
  if (off == 8U) {
    return pk.text_w1;
  }
  return LoadBe8TextWord(pk.text, off);
}

inline void StoreTextLeafSamples(PageFrame::IndexPivotHint& hint,
                                 const IndexLeafTextBounds& bounds) noexcept {
  for (std::size_t k = 0U; k < 7U; ++k) {
    hint.pivots[2U + k] = std::bit_cast<std::int64_t>(bounds.sample_words[k]);
  }
  const std::uint64_t packed_lo = static_cast<std::uint64_t>(bounds.sample_indices[0]) |
                                  (static_cast<std::uint64_t>(bounds.sample_indices[1]) << 16U) |
                                  (static_cast<std::uint64_t>(bounds.sample_indices[2]) << 32U) |
                                  (static_cast<std::uint64_t>(bounds.sample_indices[3]) << 48U);
  const std::uint64_t packed_hi = static_cast<std::uint64_t>(bounds.sample_indices[4]) |
                                  (static_cast<std::uint64_t>(bounds.sample_indices[5]) << 16U) |
                                  (static_cast<std::uint64_t>(bounds.sample_indices[6]) << 32U);
  hint.pivots[9] = std::bit_cast<std::int64_t>(packed_lo);
  hint.pivots[10] = std::bit_cast<std::int64_t>(packed_hi);
}

struct TextLeafSearchRange {
  std::uint32_t lo = 0U;
  std::uint32_t hi = 0U;
};

inline void NarrowTextLeafWithSamples(const PageFrame::IndexPivotHint& hint, std::uint64_t tw,
                                      bool desc0, TextLeafSearchRange& range) noexcept {
  const auto packed_lo = std::bit_cast<std::uint64_t>(hint.pivots[9]);
  if (packed_lo == 0U) {
    return;
  }
  static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
  const std::int64_t* const piv = hint.pivots.data();
  const auto packed_hi = std::bit_cast<std::uint64_t>(piv[10]);
  const auto pw = [piv](std::size_t k) noexcept -> std::uint64_t {
    return std::bit_cast<std::uint64_t>(piv[2U + k]);
  };
  const auto is_less = [desc0, tw](std::uint64_t w) noexcept -> bool {
    return desc0 ? (w > tw) : (w < tw);
  };
  const auto is_le = [desc0, tw](std::uint64_t w) noexcept -> bool {
    return desc0 ? (w >= tw) : (w <= tw);
  };
  std::size_t lo_k = is_less(pw(3U)) ? 4U : 0U;
  lo_k += is_less(pw(lo_k + 1U)) ? 2U : 0U;
  lo_k += is_less(pw(lo_k)) ? 1U : 0U;
  std::size_t hi_k = is_le(pw(3U)) ? 4U : 0U;
  hi_k += is_le(pw(hi_k + 1U)) ? 2U : 0U;
  hi_k += is_le(pw(hi_k)) ? 1U : 0U;
  const auto idx_at = [packed_lo, packed_hi](std::size_t k) noexcept -> std::uint32_t {
    const std::uint64_t word = k < 4U ? packed_lo : packed_hi;
    return static_cast<std::uint32_t>((word >> ((k & 3U) * 16U)) & 0xFFFFU);
  };
  if (lo_k > 0U) {
    range.lo = idx_at(lo_k - 1U) + 1U;
  }
  if (hi_k < 7U) {
    range.hi = idx_at(hi_k);
  }
}

inline void UpdateTextLeafSamplesOnInsert(PageFrame::IndexPivotHint& hint,
                                          std::size_t ins_idx) noexcept {
  if (hint.pivots[9] == 0) {
    return;
  }
  if (hint.cell_count >= 65535U) [[unlikely]] {
    hint.pivots[4] = 0;
    hint.pivots[9] = 0;
    return;
  }
  const auto packed_lo = std::bit_cast<std::uint64_t>(hint.pivots[9]);
  const auto packed_hi = std::bit_cast<std::uint64_t>(hint.pivots[10]);
  if (hint.cell_count < 32767U && ins_idx < 32768U) [[likely]] {
    const std::uint64_t ins4 = static_cast<std::uint64_t>(ins_idx) * 0x0001000100010001ULL;
    const std::uint64_t inc_lo =
        (((packed_lo | 0x8000800080008000ULL) - ins4) >> 15U) & 0x0001000100010001ULL;
    const std::uint64_t ins3 = static_cast<std::uint64_t>(ins_idx) * 0x0000000100010001ULL;
    const std::uint64_t inc_hi =
        (((packed_hi | 0x0000800080008000ULL) - ins3) >> 15U) & 0x0000000100010001ULL;
    hint.pivots[9] = std::bit_cast<std::int64_t>(packed_lo + inc_lo);
    hint.pivots[10] = std::bit_cast<std::int64_t>(packed_hi + inc_hi);
    return;
  }
  std::uint64_t upd_lo = 0U;
  for (std::size_t k = 0U; k < 4U; ++k) {
    auto idx = static_cast<std::uint32_t>((packed_lo >> (k * 16U)) & 0xFFFFU);
    if (ins_idx <= idx) {
      ++idx;
    }
    upd_lo |= static_cast<std::uint64_t>(idx) << (k * 16U);
  }
  std::uint64_t upd_hi = 0U;
  for (std::size_t k = 0U; k < 3U; ++k) {
    auto idx = static_cast<std::uint32_t>((packed_hi >> (k * 16U)) & 0xFFFFU);
    if (ins_idx <= idx) {
      ++idx;
    }
    upd_hi |= static_cast<std::uint64_t>(idx) << (k * 16U);
  }
  hint.pivots[9] = std::bit_cast<std::int64_t>(upd_lo);
  hint.pivots[10] = std::bit_cast<std::int64_t>(upd_hi);
}

inline void UpdateTextLeafSamplesOnDelete(PageFrame::IndexPivotHint& hint,
                                          std::size_t del_idx) noexcept {
  if (hint.pivots[9] == 0) {
    return;
  }
  const auto packed_lo = std::bit_cast<std::uint64_t>(hint.pivots[9]);
  const auto packed_hi = std::bit_cast<std::uint64_t>(hint.pivots[10]);
  constexpr std::uint64_t kOnes = 0x0001000100010001ULL;
  constexpr std::uint64_t kMsb4 = 0x8000800080008000ULL;
  constexpr std::uint64_t kMsb3 = 0x0000800080008000ULL;
  // All SQLite B-tree leaf cell indices satisfy idx <= (65536 - 8) / 6 = 10921 < 0x8000.
  assert(del_idx < 0x8000U);
  const std::uint64_t d4 = static_cast<std::uint64_t>(del_idx) * kOnes;
  const std::uint64_t eq_lo = packed_lo ^ d4;
  const std::uint64_t eq_hi = packed_hi ^ d4;
  if ((((eq_lo - kOnes) & ~eq_lo & kMsb4) | ((eq_hi - kOnes) & ~eq_hi & kMsb3)) != 0U) {
    hint.pivots[4] = 0;
    hint.pivots[9] = 0;
    return;
  }
  // No lane equals del_idx; for 0 <= idx, del_idx < 0x8000:
  // (0x8000 + del_idx) - idx has MSB 0 iff idx > del_idx, with zero cross-lane borrow/carry.
  const std::uint64_t base_d = d4 | kMsb4;
  const std::uint64_t dec_lo = (~(base_d - packed_lo) & kMsb4) >> 15U;
  const std::uint64_t dec_hi = (~(base_d - packed_hi) & kMsb3) >> 15U;
  hint.pivots[9] = std::bit_cast<std::int64_t>(packed_lo - dec_lo);
  hint.pivots[10] = std::bit_cast<std::int64_t>(packed_hi - dec_hi);
}

[[nodiscard]] inline PreparedIndexKey PrepareIndexKey(std::span<const SqlValue> key,
                                                      const IndexComparisonInfo& info,
                                                      RecordCodecOptions record_options,
                                                      int prefix_bias) noexcept {
  const bool allow_const = record_options.schema_format >= DatabaseSchemaFormat::Four;
  const std::size_t n = key.size();
  const std::uint16_t flags = info.fast_key_flags();
  if (n == 0U || info.columns().size() < n) {
    return PreparedIndexKey{.kind = PreparedIndexKey::Kind::Generic,
                            .allow_const = allow_const,
                            .prefix_bias = prefix_bias};
  }
  constexpr std::uint16_t kTwoOk =
      IndexComparisonInfo::kFastCol0Ok | IndexComparisonInfo::kFastCol1Ok;
  constexpr std::uint16_t kThreeOk = kTwoOk | IndexComparisonInfo::kFastCol2Ok;
  const SqlValue* const kp = key.data();
  const SqlValueType t0 = kp[0].type();
  if (t0 == SqlValueType::Integer) {
    if ((n == 2U && (flags & kTwoOk) == kTwoOk && kp[1].type() == SqlValueType::Integer) ||
        (n == 3U && (flags & kThreeOk) == kThreeOk && kp[1].type() == SqlValueType::Integer &&
         kp[2].type() == SqlValueType::Integer)) [[likely]] {
      const bool has_third = n == 3U;
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TwoInt64,
          .allow_const = allow_const,
          .desc0 = (flags & IndexComparisonInfo::kFastCol0Desc) != 0U,
          .desc1 = (flags & IndexComparisonInfo::kFastCol1Desc) != 0U,
          .desc2 = has_third && (flags & IndexComparisonInfo::kFastCol2Desc) != 0U,
          .has_third_int64 = has_third,
          .prefix_bias = prefix_bias,
          .target0 = SqlValueAccess::Integer(kp[0]),
          .target1 = SqlValueAccess::Integer(kp[1]),
          .target2 = has_third ? SqlValueAccess::Integer(kp[2]) : 0,
      };
    }
    if (n == 1U && (flags & IndexComparisonInfo::kFastCol0Ok) != 0U) {
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::OneInt64,
          .allow_const = allow_const,
          .desc0 = (flags & IndexComparisonInfo::kFastCol0Desc) != 0U,
          .prefix_bias = prefix_bias,
          .target0 = SqlValueAccess::Integer(kp[0]),
      };
    }
  } else if (t0 == SqlValueType::Text &&
             (flags & (IndexComparisonInfo::kFastCol0Ok | IndexComparisonInfo::kFastCol0Binary)) ==
                 (IndexComparisonInfo::kFastCol0Ok | IndexComparisonInfo::kFastCol0Binary)) {
    const bool ok =
        n == 1U ||
        (n == 2U && (flags & IndexComparisonInfo::kFastCol1Ok) != 0U &&
         kp[1].type() == SqlValueType::Integer) ||
        (n == 3U && (flags & kThreeOk) == kThreeOk && kp[1].type() == SqlValueType::Integer &&
         kp[2].type() == SqlValueType::Integer);
    if (ok) [[likely]] {
      const std::string_view sv = SqlValueAccess::Text(kp[0]).bytes();
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TextBinary,
          .allow_const = allow_const,
          .desc0 = (flags & IndexComparisonInfo::kFastCol0Desc) != 0U,
          .desc1 = n >= 2U && (flags & IndexComparisonInfo::kFastCol1Desc) != 0U,
          .desc2 = n == 3U && (flags & IndexComparisonInfo::kFastCol2Desc) != 0U,
          .has_second_int64 = n >= 2U,
          .has_third_int64 = n == 3U,
          .prefix_bias = prefix_bias,
          .target1 = n >= 2U ? SqlValueAccess::Integer(kp[1]) : 0,
          .target2 = n == 3U ? SqlValueAccess::Integer(kp[2]) : 0,
          .text = sv,
          .text_w0 = LoadBe8TextWord(sv, 0U),
          .text_w1 = sv.size() > 8U ? LoadBe8TextWord(sv, 8U) : 0U,
      };
    }
  }
  return PreparedIndexKey{.kind = PreparedIndexKey::Kind::Generic,
                          .allow_const = allow_const,
                          .prefix_bias = prefix_bias};
}

[[nodiscard]] inline ByteView TryEncodePreparedIndexRecord(
    const PreparedIndexKey& pk, std::span<const SqlValue> values,
    std::array<std::byte, 256>& buf) noexcept {
  if (values.size() == 2U) [[likely]] {
    if (pk.kind == PreparedIndexKey::Kind::TwoInt64 && !pk.has_third_int64) {
      const RecordIntSpec s0 = SelectRecordIntSpec(pk.target0, pk.allow_const);
      const RecordIntSpec s1 = SelectRecordIntSpec(pk.target1, pk.allow_const);
      std::byte* const dst = buf.data();
      dst[0] = std::byte{3};
      dst[1] = static_cast<std::byte>(s0.serial_type);
      dst[2] = static_cast<std::byte>(s1.serial_type);
      EncodeRecordSignedInt(dst + 3U, pk.target0, s0.byte_len);
      EncodeRecordSignedInt(dst + 3U + s0.byte_len, pk.target1, s1.byte_len);
      return ByteView{dst, 3U + s0.byte_len + s1.byte_len};
    }
    if (pk.kind == PreparedIndexKey::Kind::TextBinary && pk.has_second_int64 &&
        !pk.has_third_int64 && pk.text.size() <= 57U) {
      const std::size_t len = pk.text.size();
      const RecordIntSpec s1 = SelectRecordIntSpec(pk.target1, pk.allow_const);
      std::byte* const dst = buf.data();
      dst[0] = std::byte{3};
      dst[1] = static_cast<std::byte>(13U + (2U * len));
      dst[2] = static_cast<std::byte>(s1.serial_type);
      if (len != 0U) {
        CopySmallCellBytes(dst + 3U, reinterpret_cast<const std::byte*>(pk.text.data()), len);
      }
      EncodeRecordSignedInt(dst + 3U + len, pk.target1, s1.byte_len);
      return ByteView{dst, 3U + len + s1.byte_len};
    }
  }
  return TryEncodeIndexRecordStack(values, pk.allow_const, buf);
}

[[nodiscard]] inline PreparedIndexKey PrepareIndexKey(std::span<const SqlValue> key,
                                                      std::span<const IndexColumnOrder> columns,
                                                      RecordCodecOptions record_options,
                                                      int prefix_bias) noexcept {
  const auto has_default_null_placement = [](const IndexColumnOrder& col) noexcept {
    return col.null_placement() == (col.direction() == IndexSortDirection::Descending
                                        ? IndexNullPlacement::Last
                                        : IndexNullPlacement::First);
  };
  const auto valid_dir = [](const IndexColumnOrder& col) noexcept {
    return col.direction() == IndexSortDirection::Ascending ||
           col.direction() == IndexSortDirection::Descending;
  };
  const bool allow_const = record_options.schema_format >= DatabaseSchemaFormat::Four;
  if (key.empty() || columns.size() < key.size()) {
    return PreparedIndexKey{.kind = PreparedIndexKey::Kind::Generic,
                            .allow_const = allow_const,
                            .prefix_bias = prefix_bias};
  }
  if ((key.size() == 2U || (key.size() == 3U && key[2].type() == SqlValueType::Integer &&
                            has_default_null_placement(columns[2]) && valid_dir(columns[2]))) &&
      key[0].type() == SqlValueType::Integer && key[1].type() == SqlValueType::Integer &&
      has_default_null_placement(columns[0]) && has_default_null_placement(columns[1]) &&
      valid_dir(columns[0]) && valid_dir(columns[1])) [[likely]] {
    const bool has_third = key.size() == 3U;
    return PreparedIndexKey{
        .kind = PreparedIndexKey::Kind::TwoInt64,
        .allow_const = allow_const,
        .desc0 = columns[0].direction() == IndexSortDirection::Descending,
        .desc1 = columns[1].direction() == IndexSortDirection::Descending,
        .desc2 = has_third && columns[2].direction() == IndexSortDirection::Descending,
        .has_third_int64 = has_third,
        .prefix_bias = prefix_bias,
        .target0 = key[0].integer_value().value_or(0),
        .target1 = key[1].integer_value().value_or(0),
        .target2 = has_third ? key[2].integer_value().value_or(0) : 0,
    };
  }
  const bool second_int_ok = key.size() >= 2U && key[1].type() == SqlValueType::Integer &&
                             has_default_null_placement(columns[1]) && valid_dir(columns[1]);
  const bool third_int_ok = key.size() == 3U && key[2].type() == SqlValueType::Integer &&
                            has_default_null_placement(columns[2]) && valid_dir(columns[2]);
  if ((key.size() == 1U || (key.size() == 2U && second_int_ok) ||
       (key.size() == 3U && second_int_ok && third_int_ok)) &&
      key[0].type() == SqlValueType::Text && &columns[0].collation() == &BinaryCollation() &&
      has_default_null_placement(columns[0]) && valid_dir(columns[0])) {
    if (const auto text_val = key[0].text_value(); text_val.has_value()) {
      const std::string_view sv = text_val->bytes();
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TextBinary,
          .allow_const = allow_const,
          .desc0 = columns[0].direction() == IndexSortDirection::Descending,
          .desc1 = key.size() >= 2U && columns[1].direction() == IndexSortDirection::Descending,
          .desc2 = key.size() == 3U && columns[2].direction() == IndexSortDirection::Descending,
          .has_second_int64 = key.size() >= 2U,
          .has_third_int64 = key.size() == 3U,
          .prefix_bias = prefix_bias,
          .target1 = key.size() >= 2U ? key[1].integer_value().value_or(0) : 0,
          .target2 = key.size() == 3U ? key[2].integer_value().value_or(0) : 0,
          .text = sv,
          .text_w0 = LoadBe8TextWord(sv, 0U),
          .text_w1 = sv.size() > 8U ? LoadBe8TextWord(sv, 8U) : 0U,
      };
    }
  }
  if (key.size() == 1U && key[0].type() == SqlValueType::Integer &&
      has_default_null_placement(columns[0]) &&
      (columns[0].direction() == IndexSortDirection::Ascending ||
       columns[0].direction() == IndexSortDirection::Descending)) {
    return PreparedIndexKey{
        .kind = PreparedIndexKey::Kind::OneInt64,
        .allow_const = allow_const,
        .desc0 = columns[0].direction() == IndexSortDirection::Descending,
        .prefix_bias = prefix_bias,
        .target0 = key[0].integer_value().value_or(0),
    };
  }
  return PreparedIndexKey{.kind = PreparedIndexKey::Kind::Generic,
                          .allow_const = allow_const,
                          .prefix_bias = prefix_bias};
}

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
inline void NarrowInt64InteriorRange(const BtreePageView& view, const PageFrame* frame,
                                     std::uint64_t hint_key, const PreparedIndexKey& pk,
                                     std::uint32_t& lo, std::uint32_t& hi) noexcept {
  const auto n = static_cast<std::uint32_t>(view.cell_count());
  if (frame == nullptr || hint_key == 0U || n < 16U) {
    return;
  }
  PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
  const std::uint64_t pkey = hint_key ^ (pk.desc0 ? 0x2000000000000001ULL : 0x2000000000000000ULL);
  if (hint.state != 2U || hint.key != pkey || hint.cell_count != n) {
    if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
      if (view.TryBuildIndexInt64Pivots(pk.allow_const, pk.desc0, hint.pivots)) {
        hint.key = pkey;
        hint.cell_count = static_cast<std::uint16_t>(n);
        hint.state = 2U;
      } else {
        hint.key = pkey;
        hint.cell_count = static_cast<std::uint16_t>(n);
        hint.state = 3U;
      }
    }
  }
  if (hint.state == 2U) [[likely]] {
    static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
    const std::int64_t* const piv = hint.pivots.data();
    std::uint32_t k_lo = 1U;
    std::uint32_t k_hi = 1U;
    for (int step = 0; step < 4; ++step) {
      const std::int64_t p_lo = piv[k_lo - 1U];
      const std::int64_t p_hi = piv[k_hi - 1U];
      k_lo = (k_lo << 1U) +
             static_cast<std::uint32_t>(pk.desc0 ? (p_lo > pk.target0) : (p_lo < pk.target0));
      k_hi = (k_hi << 1U) +
             static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= pk.target0) : (p_hi <= pk.target0));
    }
    const std::uint32_t j_lo = k_lo - 16U;
    const std::uint32_t j_hi = k_hi - 16U;
    lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
    hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
  }
}
#endif

[[nodiscard]] inline bool TrySearchIndexPagePrepared(
    const BtreePageView& view, const PreparedIndexKey& pk, std::span<const SqlValue> key,
    std::span<const IndexColumnOrder> columns, RecordCodecOptions record_options,
    BtreePageSearchResult& result_out, [[maybe_unused]] const PageFrame* frame = nullptr,
    [[maybe_unused]] std::uint64_t hint_key = 0U) noexcept {
  const auto n = static_cast<std::uint32_t>(view.cell_count());
  if (n == 0U) {
    result_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  if (pk.kind == PreparedIndexKey::Kind::TwoInt64) [[likely]] {
    const IndexTwoInt64ProbeOptions opts{
        .target0 = pk.target0,
        .target1 = pk.target1,
        .prefix_bias = pk.prefix_bias,
        .descending0 = pk.desc0,
        .descending1 = pk.desc1,
        .allow_const_ints = pk.allow_const,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
    };
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (view.is_leaf() && frame != nullptr && hint_key != 0U && n >= 8U) [[likely]] {
      PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
      if (hint.state != 7U || hint.key != pkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          IndexLeafInt64Bounds bounds{};
          if (view.TryBuildIndexInt64LeafBounds(pk.allow_const, pk.desc0, bounds)) {
            hint.key = pkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.pivots[0] = bounds.k_first;
            hint.pivots[1] = bounds.k_last;
            hint.state = 7U;
          } else {
            hint.key = pkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      if (hint.state == 7U) [[likely]] {
        const std::int64_t kf = hint.pivots[0];
        const std::int64_t kl = hint.pivots[1];
        if (!pk.desc0 ? (pk.target0 < kf) : (pk.target0 > kf)) {
          result_out =
              BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
          return true;
        }
        if (!pk.desc0 ? (pk.target0 > kl) : (pk.target0 < kl)) {
          result_out =
              BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
          return true;
        }
        const std::uint64_t span =
            pk.desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(kl))
                     : (static_cast<std::uint64_t>(kl) - static_cast<std::uint64_t>(kf));
        if (span > 0U) [[likely]] {
          const std::uint64_t delta =
              pk.desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(pk.target0))
                       : (static_cast<std::uint64_t>(pk.target0) - static_cast<std::uint64_t>(kf));
          std::uint32_t guess = 0U;
          if (delta < (std::uint64_t{1} << 40U)) [[likely]] {
            const std::uint64_t num = delta * static_cast<std::uint64_t>(n - 1U);
            if (span <= std::numeric_limits<std::uint32_t>::max() &&
                num <= std::numeric_limits<std::uint32_t>::max()) [[likely]] {
              guess = static_cast<std::uint32_t>(num) / static_cast<std::uint32_t>(span);
            } else {
              guess = static_cast<std::uint32_t>(num / span);
            }
          } else {
            guess = static_cast<std::uint32_t>(
                (static_cast<double>(delta) / static_cast<double>(span)) *
                static_cast<double>(n - 1U));
          }
          if (guess >= n) {
            guess = n - 1U;
          }
          if (view.TrySearchIndexTwoInt64WithGuess(opts, guess, result_out)) {
            return true;
          }
        }
      }
    }
#endif
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (!view.is_leaf()) {
      NarrowInt64InteriorRange(view, frame, hint_key, pk, lo, hi);
    }
#endif
    if (view.TrySearchIndexTwoInt64Range(opts, lo, hi, result_out)) {
      return true;
    }
  } else if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
    const std::string_view sv = pk.text;
    const IndexTextProbeOptions opts{
        .target = sv,
        .prefix_bias = pk.prefix_bias,
        .descending = pk.desc0,
        .allow_const_ints = pk.allow_const,
        .has_second_int64 = pk.has_second_int64,
        .target1 = pk.target1,
        .descending1 = pk.desc1,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
        .has_precomputed_words = true,
        .target_w0 = pk.text_w0,
        .target_w1 = pk.text_w1,
    };
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (view.is_leaf() && frame != nullptr && hint_key != 0U && n >= 8U) [[likely]] {
      PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x8000000000000001ULL : 0x8000000000000000ULL);
      if (hint.state != 8U || hint.key != pkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          IndexLeafTextBounds bounds{};
          if (view.TryBuildIndexTextLeafBounds(pk.allow_const, pk.desc0, bounds)) {
            hint.key = pkey;
            hint.prefix_word = bounds.prefix_word;
            hint.pivots[0] = std::bit_cast<std::int64_t>(bounds.w_first);
            hint.pivots[1] = std::bit_cast<std::int64_t>(bounds.w_last);
            if (bounds.same_text_int64) {
              hint.pivots[2] = bounds.second_first;
              hint.pivots[3] = bounds.second_last;
              hint.pivots[4] = static_cast<std::int64_t>(
                  0x10000ULL | static_cast<std::uint64_t>(bounds.same_text_len));
              hint.pivots[9] = 0;
            } else if (bounds.has_samples) {
              StoreTextLeafSamples(hint, bounds);
            } else {
              hint.pivots[4] = 0;
              hint.pivots[9] = 0;
            }
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.prefix_len = bounds.prefix_len;
            hint.state = 8U;
          } else {
            hint.key = pkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      if (hint.state == 8U && sv.size() >= hint.prefix_len) [[likely]] {
        const std::uint64_t tp =
            hint.prefix_len == 0U ? 0U : (pk.text_w0 >> ((8U - hint.prefix_len) * 8U));
        if (tp != hint.prefix_word) {
          if (!pk.desc0 ? (tp < hint.prefix_word) : (tp > hint.prefix_word)) {
            result_out =
                BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
          } else {
            result_out =
                BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
          }
          return true;
        }
        const std::uint64_t tw = PreparedTextWordAt(pk, hint.prefix_len);
        const auto wf = std::bit_cast<std::uint64_t>(hint.pivots[0]);
        const auto wl = std::bit_cast<std::uint64_t>(hint.pivots[1]);
        if (!pk.desc0 ? (tw < wf) : (tw > wf)) {
          result_out =
              BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
          return true;
        }
        if (!pk.desc0 ? (tw > wl) : (tw < wl)) {
          result_out =
              BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
          return true;
        }
        if (wf != wl && hint.pivots[9] != 0) [[likely]] {
          TextLeafSearchRange range{.lo = lo, .hi = hi};
          NarrowTextLeafWithSamples(hint, tw, pk.desc0, range);
          lo = range.lo;
          hi = range.hi;
        }
      }
    }
    if (frame != nullptr && hint_key != 0U && !view.is_leaf() && n >= 16U) {
      PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x4000000000000001ULL : 0x4000000000000000ULL);
      if (hint.state != 4U || hint.key != pkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          IndexTextPivotBuildResult built{};
          if (view.TryBuildIndexTextPivots(pk.allow_const, pk.desc0, built)) {
            hint.key = pkey;
            hint.prefix_word = built.prefix_word;
            hint.pivots = built.pivots;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.prefix_len = built.prefix_len;
            hint.state = 4U;
          } else {
            hint.key = pkey;
            hint.cell_count = static_cast<std::uint16_t>(n);
            hint.state = 3U;
          }
        }
      }
      if (hint.state == 4U && sv.size() >= hint.prefix_len) [[likely]] {
        const bool pref_ok = hint.prefix_len == 0U ||
                             (pk.text_w0 >> ((8U - hint.prefix_len) * 8U)) == hint.prefix_word;
        if (pref_ok) {
          static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
          const std::int64_t* const piv = hint.pivots.data();
          const std::uint64_t tw = PreparedTextWordAt(pk, hint.prefix_len);
          std::uint32_t k_lo = 1U;
          std::uint32_t k_hi = 1U;
          for (int step = 0; step < 4; ++step) {
            const auto p_lo = std::bit_cast<std::uint64_t>(piv[k_lo - 1U]);
            const auto p_hi = std::bit_cast<std::uint64_t>(piv[k_hi - 1U]);
            k_lo = (k_lo << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_lo > tw) : (p_lo < tw));
            k_hi =
                (k_hi << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= tw) : (p_hi <= tw));
          }
          const std::uint32_t j_lo = k_lo - 16U;
          const std::uint32_t j_hi = k_hi - 16U;
          lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
          hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
        }
      }
    }
#endif
    if (view.TrySearchIndexTextBinaryRange(opts, lo, hi, result_out)) {
      return true;
    }
  } else if (pk.kind == PreparedIndexKey::Kind::OneInt64) {
    const IndexInt64ProbeOptions probe_options{
        .target = pk.target0,
        .prefix_bias = pk.prefix_bias,
        .descending = pk.desc0,
        .allow_const_ints = pk.allow_const,
    };
    if (pk.prefix_bias == 0) {
      if (view.TrySearchIndexInt64(probe_options, result_out)) {
        return true;
      }
    } else {
      std::uint32_t lo = 0U;
      std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (!view.is_leaf()) {
        NarrowInt64InteriorRange(view, frame, hint_key, pk, lo, hi);
      }
#endif
      if (view.TrySearchIndexInt64Range(probe_options, lo, hi, result_out)) {
        return true;
      }
    }
  }

  const EqualPrefixResult eq_mode =
      pk.prefix_bias == 0
          ? EqualPrefixResult::Equivalent
          : (pk.prefix_bias > 0 ? EqualPrefixResult::Greater : EqualPrefixResult::Less);
  std::size_t lower = 0U;
  std::size_t upper = view.cell_count();
  std::size_t index = 0U;
  int comparison = -1;
  while (lower < upper) {
    index = lower + ((upper - lower - 1U) / 2U);
    ByteView local_payload{};
    if (!view.TryDecodeIndexLocalCell(index, local_payload)) {
      return false;
    }
    auto cmp = CompareEncodedIndexRecord(local_payload, key, columns, eq_mode, record_options);
    if (!cmp.has_value()) {
      return false;
    }
    if (cmp->ordering == std::weak_ordering::less) {
      lower = index + 1U;
      comparison = -1;
    } else if (cmp->ordering == std::weak_ordering::greater) {
      upper = index;
      comparison = 1;
    } else {
      result_out =
          BtreePageSearchResult{.cell_index = index, .insertion_index = index, .comparison = 0};
      return true;
    }
  }
  result_out = BtreePageSearchResult{
      .cell_index = index, .insertion_index = lower, .comparison = comparison};
  return true;
}

inline bool BtreeWriterCore::TrySearchCachedIndexPageRaw(
    const RawIndexPageView& raw_page, const PreparedIndexKey& pk, const PageFrame& frame,
    std::uint64_t hint_key, BtreePageSearchResult& result_out) noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  const auto n = static_cast<std::uint32_t>(raw_page.cell_count);
  if (n == 0U) {
    result_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  if (pk.kind == PreparedIndexKey::Kind::TwoInt64) [[likely]] {
    const IndexTwoInt64ProbeOptions opts{
        .target0 = pk.target0,
        .target1 = pk.target1,
        .prefix_bias = pk.prefix_bias,
        .descending0 = pk.desc0,
        .descending1 = pk.desc1,
        .allow_const_ints = pk.allow_const,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
    };
    if (raw_page.is_leaf) {
      if (n >= 8U) [[likely]] {
        const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
        const std::uint64_t pkey =
            hint_key ^ (pk.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
        if (hint.state == 7U && hint.key == pkey && hint.cell_count == n) [[likely]] {
          const std::int64_t kf = hint.pivots[0];
          const std::int64_t kl = hint.pivots[1];
          if (!pk.desc0 ? (pk.target0 < kf) : (pk.target0 > kf)) {
            result_out =
                BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
            return true;
          }
          if (!pk.desc0 ? (pk.target0 > kl) : (pk.target0 < kl)) {
            result_out =
                BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
            return true;
          }
          const std::uint64_t span =
              pk.desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(kl))
                       : (static_cast<std::uint64_t>(kl) - static_cast<std::uint64_t>(kf));
          if (span > 0U) [[likely]] {
            const std::uint64_t delta =
                pk.desc0
                    ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(pk.target0))
                    : (static_cast<std::uint64_t>(pk.target0) - static_cast<std::uint64_t>(kf));
            std::uint32_t guess = 0U;
            if (delta < (std::uint64_t{1} << 40U)) [[likely]] {
              const std::uint64_t num = delta * static_cast<std::uint64_t>(n - 1U);
              if (span <= std::numeric_limits<std::uint32_t>::max() &&
                  num <= std::numeric_limits<std::uint32_t>::max()) [[likely]] {
                guess = static_cast<std::uint32_t>(num) / static_cast<std::uint32_t>(span);
              } else {
                guess = static_cast<std::uint32_t>(num / span);
              }
            } else {
              guess = static_cast<std::uint32_t>(
                  (static_cast<double>(delta) / static_cast<double>(span)) *
                  static_cast<double>(n - 1U));
            }
            if (guess >= n) {
              guess = n - 1U;
            }
            if (BtreePageView::TrySearchRawIndexTwoInt64WithGuess(raw_page, opts, guess,
                                                                  result_out)) {
              return true;
            }
          }
        } else if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          return false;
        }
      }
      return BtreePageView::TrySearchRawIndexTwoInt64Range(raw_page, opts, 0U, n, result_out);
    }
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
    if (n >= 16U) [[likely]] {
      const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x2000000000000001ULL : 0x2000000000000000ULL);
      if (hint.state == 2U && hint.key == pkey && hint.cell_count == n) [[likely]] {
        static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
        const std::int64_t* const piv = hint.pivots.data();
        std::uint32_t k_lo = 1U;
        std::uint32_t k_hi = 1U;
        for (int step = 0; step < 4; ++step) {
          const std::int64_t p_lo = piv[k_lo - 1U];
          const std::int64_t p_hi = piv[k_hi - 1U];
          k_lo = (k_lo << 1U) +
                 static_cast<std::uint32_t>(pk.desc0 ? (p_lo > pk.target0) : (p_lo < pk.target0));
          k_hi = (k_hi << 1U) +
                 static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= pk.target0) : (p_hi <= pk.target0));
        }
        const std::uint32_t j_lo = k_lo - 16U;
        const std::uint32_t j_hi = k_hi - 16U;
        lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
        hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
      } else if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
        return false;
      }
    }
    return BtreePageView::TrySearchRawIndexTwoInt64Range(raw_page, opts, lo, hi, result_out);
  }
  if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
    const std::string_view sv = pk.text;
    const IndexTextProbeOptions opts{
        .target = sv,
        .prefix_bias = pk.prefix_bias,
        .descending = pk.desc0,
        .allow_const_ints = pk.allow_const,
        .has_second_int64 = pk.has_second_int64,
        .target1 = pk.target1,
        .descending1 = pk.desc1,
        .has_third_int64 = pk.has_third_int64,
        .target2 = pk.target2,
        .descending2 = pk.desc2,
        .has_precomputed_words = true,
        .target_w0 = pk.text_w0,
        .target_w1 = pk.text_w1,
    };
    if (raw_page.is_leaf) {
      std::uint32_t lo = 0U;
      std::uint32_t hi = n;
      if (n >= 8U) [[likely]] {
        const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
        const std::uint64_t pkey =
            hint_key ^ (pk.desc0 ? 0x8000000000000001ULL : 0x8000000000000000ULL);
        if (hint.state == 8U && hint.key == pkey && hint.cell_count == n) [[likely]] {
          if (sv.size() >= hint.prefix_len) [[likely]] {
            const std::uint64_t tp =
                hint.prefix_len == 0U ? 0U : (pk.text_w0 >> ((8U - hint.prefix_len) * 8U));
            if (tp != hint.prefix_word) {
              if (!pk.desc0 ? (tp < hint.prefix_word) : (tp > hint.prefix_word)) {
                result_out =
                    BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
              } else {
                result_out = BtreePageSearchResult{
                    .cell_index = n - 1U, .insertion_index = n, .comparison = -1};
              }
              return true;
            }
            const std::uint64_t tw = PreparedTextWordAt(pk, hint.prefix_len);
            const auto wf = std::bit_cast<std::uint64_t>(hint.pivots[0]);
            const auto wl = std::bit_cast<std::uint64_t>(hint.pivots[1]);
            if (!pk.desc0 ? (tw < wf) : (tw > wf)) {
              result_out =
                  BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
              return true;
            }
            if (!pk.desc0 ? (tw > wl) : (tw < wl)) {
              result_out = BtreePageSearchResult{
                  .cell_index = n - 1U, .insertion_index = n, .comparison = -1};
              return true;
            }
            if (wf != wl && hint.pivots[9] != 0) [[likely]] {
              TextLeafSearchRange range{.lo = lo, .hi = hi};
              NarrowTextLeafWithSamples(hint, tw, pk.desc0, range);
              lo = range.lo;
              hi = range.hi;
            } else if (wf == wl && pk.has_second_int64 && !pk.has_third_int64 &&
                       hint.pivots[9] == 0 && hint.pivots[4] != 0) {
              const auto hlen =
                  static_cast<std::size_t>(static_cast<std::uint64_t>(hint.pivots[4]) & 0xFFFFU);
              if (sv.size() == hlen) [[likely]] {
                const std::int64_t sf = hint.pivots[2];
                const std::int64_t sl = hint.pivots[3];
                if (!pk.desc1 ? (sf <= sl) : (sf >= sl)) [[likely]] {
                  if (!pk.desc1 ? (pk.target1 < sf) : (pk.target1 > sf)) {
                    result_out = BtreePageSearchResult{
                        .cell_index = 0U, .insertion_index = 0U, .comparison = 1};
                    return true;
                  }
                  if (!pk.desc1 ? (pk.target1 > sl) : (pk.target1 < sl)) {
                    result_out = BtreePageSearchResult{
                        .cell_index = n - 1U, .insertion_index = n, .comparison = -1};
                    return true;
                  }
                }
              }
            }
          }
        } else if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          return false;
        }
      }
      return BtreePageView::TrySearchRawIndexTextBinaryRange(raw_page, opts, lo, hi, result_out);
    }
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
    if (n >= 16U) {
      const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
      const std::uint64_t pkey =
          hint_key ^ (pk.desc0 ? 0x4000000000000001ULL : 0x4000000000000000ULL);
      if (hint.state == 4U && hint.key == pkey && hint.cell_count == n) [[likely]] {
        if (sv.size() >= hint.prefix_len) [[likely]] {
          const bool pref_ok = hint.prefix_len == 0U ||
                               (pk.text_w0 >> ((8U - hint.prefix_len) * 8U)) == hint.prefix_word;
          if (pref_ok) {
            static_assert(std::tuple_size_v<decltype(hint.pivots)> == 15U);
            const std::int64_t* const piv = hint.pivots.data();
            const std::uint64_t tw = PreparedTextWordAt(pk, hint.prefix_len);
            std::uint32_t k_lo = 1U;
            std::uint32_t k_hi = 1U;
            for (int step = 0; step < 4; ++step) {
              const auto p_lo = std::bit_cast<std::uint64_t>(piv[k_lo - 1U]);
              const auto p_hi = std::bit_cast<std::uint64_t>(piv[k_hi - 1U]);
              k_lo =
                  (k_lo << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_lo > tw) : (p_lo < tw));
              k_hi =
                  (k_hi << 1U) + static_cast<std::uint32_t>(pk.desc0 ? (p_hi >= tw) : (p_hi <= tw));
            }
            const std::uint32_t j_lo = k_lo - 16U;
            const std::uint32_t j_hi = k_hi - 16U;
            lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
            hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
          }
        }
      } else if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
        return false;
      }
    }
    return BtreePageView::TrySearchRawIndexTextBinaryRange(raw_page, opts, lo, hi, result_out);
  }
  return false;
#else
  (void)raw_page;
  (void)pk;
  (void)frame;
  (void)hint_key;
  (void)result_out;
  return false;
#endif
}

inline bool BtreeWriterCore::VerifyLastIndexLeafTwoInt64(
    PageNumber root_page, const BtreePageGeometry& geom, const PreparedIndexKey& pk,
    const PageCache* fast_cache, std::uint32_t page_count, const FastRootEntry& entry,
    PageNumber& leaf_out, PageCache::BorrowableSlot* slot_out) const noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (entry.last_index_write_generation != pager_->write_transaction_generation()) {
    return false;
  }
  const PageNumber lp = entry.last_index_leaf;
  if (lp.value() == 0U || lp == root_page || lp.value() > page_count || lp == geom.locking_page()) {
    return false;
  }
  const PageCache::BorrowableSlot slot = fast_cache->TryPeekBorrowableSlotFast(lp);
  const PageFrame* const peek = slot.frame();
  if (peek == nullptr || peek->page_number() != lp) {
    return false;
  }
  const std::uint64_t hkey = BtreePageView::HeaderHintKey(lp, geom);
  const PageFrame::HeaderHint& hh = peek->header_hint();
  if (hh.key != hkey || static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU)) !=
                            BtreePageType::LeafIndex) {
    return false;
  }
  const auto n = static_cast<std::uint32_t>((hh.word0 >> 32U) & 0xFFFFU);
  const std::uint64_t pkey = hkey ^ (pk.desc0 ? 0x7000000000000001ULL : 0x7000000000000000ULL);
  const PageFrame::IndexPivotHint& lh = peek->index_pivot_hint();
  if (lh.state != 7U || lh.key != pkey || lh.cell_count != n ||
      lh.pivots[0] != entry.last_index_k_first || lh.pivots[1] != entry.last_index_k_last) {
    return false;
  }
  leaf_out = lp;
  if (slot_out != nullptr) {
    *slot_out = slot;
  }
  return true;
#else
  (void)root_page;
  (void)geom;
  (void)pk;
  (void)fast_cache;
  (void)page_count;
  (void)entry;
  (void)leaf_out;
  (void)slot_out;
  return false;
#endif
}

inline bool BtreeWriterCore::VerifyLastIndexLeafText(
    PageNumber root_page, const BtreePageGeometry& geom, const PreparedIndexKey& pk,
    const PageCache* fast_cache, std::uint32_t page_count, const FastRootEntry& entry,
    PageNumber& leaf_out, PageCache::BorrowableSlot* slot_out) const noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (entry.last_index_write_generation != pager_->write_transaction_generation()) {
    return false;
  }
  const PageNumber lp = entry.last_index_leaf;
  if (lp.value() == 0U || lp == root_page || lp.value() > page_count || lp == geom.locking_page()) {
    return false;
  }
  const PageCache::BorrowableSlot slot = fast_cache->TryPeekBorrowableSlotFast(lp);
  const PageFrame* const peek = slot.frame();
  if (peek == nullptr || peek->page_number() != lp) {
    return false;
  }
  const std::uint64_t hkey = BtreePageView::HeaderHintKey(lp, geom);
  const PageFrame::HeaderHint& hh = peek->header_hint();
  if (hh.key != hkey || static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU)) !=
                            BtreePageType::LeafIndex) {
    return false;
  }
  const auto n = static_cast<std::uint32_t>((hh.word0 >> 32U) & 0xFFFFU);
  const std::uint64_t pkey = hkey ^ (pk.desc0 ? 0x8000000000000001ULL : 0x8000000000000000ULL);
  const PageFrame::IndexPivotHint& lh = peek->index_pivot_hint();
  if (lh.state != 8U || lh.key != pkey || lh.cell_count != n ||
      lh.prefix_len != entry.last_index_prefix_len ||
      lh.prefix_word != entry.last_index_prefix_word || lh.pivots[0] != entry.last_index_k_first ||
      lh.pivots[1] != entry.last_index_k_last) {
    return false;
  }
  leaf_out = lp;
  if (slot_out != nullptr) {
    *slot_out = slot;
  }
  return true;
#else
  (void)root_page;
  (void)geom;
  (void)pk;
  (void)fast_cache;
  (void)page_count;
  (void)entry;
  (void)leaf_out;
  (void)slot_out;
  return false;
#endif
}

inline bool BtreeWriterCore::TryMatchLastIndexLeaf(
    PageNumber root_page, const BtreePageGeometry& geom, const PreparedIndexKey& pk,
    const PageCache* fast_cache, std::uint32_t page_count, PageNumber& leaf_out,
    const FastRootEntry* known_entry, PageCache::BorrowableSlot* slot_out) const noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (fast_cache == nullptr) [[unlikely]] {
    return false;
  }
  const RootEntry* const entry = known_entry != nullptr ? known_entry : FindRootEntry(root_page);
  if (entry == nullptr || !entry->last_index_leaf_valid || entry->last_index_desc0 != pk.desc0) {
    return false;
  }
  if (pk.kind == PreparedIndexKey::Kind::TwoInt64) {
    if (entry->last_index_kind != 1U) {
      return false;
    }
    const std::int64_t kf = entry->last_index_k_first;
    const std::int64_t kl = entry->last_index_k_last;
    if (!pk.desc0 ? !(pk.target0 > kf && pk.target0 < kl) : !(pk.target0 < kf && pk.target0 > kl))
        [[likely]] {
      return false;
    }
    return VerifyLastIndexLeafTwoInt64(root_page, geom, pk, fast_cache, page_count, *entry,
                                       leaf_out, slot_out);
  }
  if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
    if (entry->last_index_kind != 2U) {
      return false;
    }
    const std::uint8_t plen = entry->last_index_prefix_len;
    if (pk.text.size() < plen) {
      return false;
    }
    if (plen != 0U && (pk.text_w0 >> ((8U - plen) * 8U)) != entry->last_index_prefix_word)
        [[likely]] {
      return false;
    }
    const std::uint64_t tw = PreparedTextWordAt(pk, plen);
    const auto wf = std::bit_cast<std::uint64_t>(entry->last_index_k_first);
    const auto wl = std::bit_cast<std::uint64_t>(entry->last_index_k_last);
    if (!pk.desc0 ? !(tw > wf && tw < wl) : !(tw < wf && tw > wl)) [[likely]] {
      return false;
    }
    return VerifyLastIndexLeafText(root_page, geom, pk, fast_cache, page_count, *entry, leaf_out,
                                   slot_out);
  }
  return false;
#else
  (void)root_page;
  (void)geom;
  (void)pk;
  (void)fast_cache;
  (void)page_count;
  (void)leaf_out;
  (void)known_entry;
  (void)slot_out;
  return false;
#endif
}

inline void BtreeWriterCore::RecordLastIndexLeaf(PageNumber root_page, PageNumber leaf_page,
                                                 std::int64_t k_first, std::int64_t k_last,
                                                 bool desc0,
                                                 const FastRootEntry* known_entry) const noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (leaf_page == root_page) {
    return;
  }
  if (const RootEntry* const entry =
          known_entry != nullptr ? known_entry : FindRootEntry(root_page);
      entry != nullptr) {
    entry->last_index_leaf = leaf_page;
    entry->last_index_k_first = k_first;
    entry->last_index_k_last = k_last;
    entry->last_index_write_generation = pager_->write_transaction_generation();
    entry->last_index_desc0 = desc0;
    entry->last_index_kind = 1U;
    entry->last_index_leaf_valid = true;
  }
#else
  (void)root_page;
  (void)leaf_page;
  (void)k_first;
  (void)k_last;
  (void)desc0;
  (void)known_entry;
#endif
}

inline void BtreeWriterCore::RecordLastIndexLeafText(
    PageNumber root_page, PageNumber leaf_page, std::uint8_t prefix_len, std::uint64_t prefix_word,
    std::uint64_t w_first, std::uint64_t w_last, bool desc0,
    const FastRootEntry* known_entry) const noexcept {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  if (leaf_page == root_page) {
    return;
  }
  if (const RootEntry* const entry =
          known_entry != nullptr ? known_entry : FindRootEntry(root_page);
      entry != nullptr) {
    entry->last_index_leaf = leaf_page;
    entry->last_index_prefix_len = prefix_len;
    entry->last_index_prefix_word = prefix_word;
    entry->last_index_k_first = std::bit_cast<std::int64_t>(w_first);
    entry->last_index_k_last = std::bit_cast<std::int64_t>(w_last);
    entry->last_index_write_generation = pager_->write_transaction_generation();
    entry->last_index_desc0 = desc0;
    entry->last_index_kind = 2U;
    entry->last_index_leaf_valid = true;
  }
#else
  (void)root_page;
  (void)leaf_page;
  (void)prefix_len;
  (void)prefix_word;
  (void)w_first;
  (void)w_last;
  (void)desc0;
  (void)known_entry;
#endif
}

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_STORAGE_BTREE_WRITER_INDEX_SEARCH_HPP_
