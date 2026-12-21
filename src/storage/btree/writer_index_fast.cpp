#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>

#include "../../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"
#include "writer_core.hpp"
#include "writer_index_search.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite {
namespace btree_internal {
namespace {

[[nodiscard]] ByteView TryEncodeIndexRecordStackSlow(std::span<const SqlValue> values,
                                                     bool allow_const,
                                                     std::array<std::byte, 256>& buf) noexcept {
  const std::size_t n = values.size();
  if (n == 0U || n > 16U) {
    return {};
  }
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

[[nodiscard]] bool TryCountLocalRecordFields(ByteView payload, std::size_t& count_out) noexcept {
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

[[nodiscard]] std::uint64_t LoadBe8TextWord(std::string_view s, std::size_t off) noexcept {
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

[[nodiscard]] PreparedIndexKey PrepareIndexKeySlow(std::span<const SqlValue> key,
                                                   const IndexComparisonInfo& info,
                                                   bool allow_const, int prefix_bias) noexcept {
  const std::size_t n = key.size();
  const std::uint16_t flags = info.fast_key_flags();
  if (n == 0U || info.columns().size() < n) {
    return PreparedIndexKey{.kind = PreparedIndexKey::Kind::Generic,
                            .allow_const = allow_const,
                            .prefix_bias = prefix_bias};
  }
  constexpr auto kThreeOk =
      static_cast<std::uint16_t>(static_cast<unsigned>(IndexComparisonInfo::kFastCol0Ok) |
                                 static_cast<unsigned>(IndexComparisonInfo::kFastCol1Ok) |
                                 static_cast<unsigned>(IndexComparisonInfo::kFastCol2Ok));
  constexpr auto kText0Ok =
      static_cast<std::uint16_t>(static_cast<unsigned>(IndexComparisonInfo::kFastCol0Ok) |
                                 static_cast<unsigned>(IndexComparisonInfo::kFastCol0Binary));
  const SqlValue* const kp = key.data();
  const SqlValueType t0 = kp[0].type();
  if (t0 == SqlValueType::Integer) {
    if (n == 3U && (flags & kThreeOk) == kThreeOk && kp[1].type() == SqlValueType::Integer &&
        kp[2].type() == SqlValueType::Integer) {
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TwoInt64,
          .allow_const = allow_const,
          .desc0 = (flags & IndexComparisonInfo::kFastCol0Desc) != 0U,
          .desc1 = (flags & IndexComparisonInfo::kFastCol1Desc) != 0U,
          .desc2 = (flags & IndexComparisonInfo::kFastCol2Desc) != 0U,
          .has_third_int64 = true,
          .prefix_bias = prefix_bias,
          .target0 = SqlValueAccess::Integer(kp[0]),
          .target1 = SqlValueAccess::Integer(kp[1]),
          .target2 = SqlValueAccess::Integer(kp[2]),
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
  } else if (t0 == SqlValueType::Text && (flags & kText0Ok) == kText0Ok) {
    const bool ok =
        n == 1U || (n == 3U && (flags & kThreeOk) == kThreeOk &&
                    kp[1].type() == SqlValueType::Integer && kp[2].type() == SqlValueType::Integer);
    if (ok) {
      const std::string_view sv = SqlValueAccess::Text(kp[0]).bytes();
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TextBinary,
          .allow_const = allow_const,
          .desc0 = (flags & IndexComparisonInfo::kFastCol0Desc) != 0U,
          .desc1 = n == 3U && (flags & IndexComparisonInfo::kFastCol1Desc) != 0U,
          .desc2 = n == 3U && (flags & IndexComparisonInfo::kFastCol2Desc) != 0U,
          .has_second_int64 = n == 3U,
          .has_third_int64 = n == 3U,
          .prefix_bias = prefix_bias,
          .target1 = n == 3U ? SqlValueAccess::Integer(kp[1]) : 0,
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

[[nodiscard]] inline PreparedIndexKey PrepareIndexKey(std::span<const SqlValue> key,
                                                      const IndexComparisonInfo& info,
                                                      RecordCodecOptions record_options,
                                                      int prefix_bias) noexcept {
  const bool allow_const = record_options.schema_format >= DatabaseSchemaFormat::Four;
  const std::uint16_t flags = info.fast_key_flags();
  constexpr auto kTwoOk =
      static_cast<std::uint16_t>(static_cast<unsigned>(IndexComparisonInfo::kFastCol0Ok) |
                                 static_cast<unsigned>(IndexComparisonInfo::kFastCol1Ok));
  const SqlValue* const kp = key.data();
  if (key.size() == 2U && info.columns().size() >= 2U && (flags & kTwoOk) == kTwoOk &&
      kp[1].type() == SqlValueType::Integer) [[likely]] {
    const SqlValueType t0 = kp[0].type();
    if (t0 == SqlValueType::Integer) {
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TwoInt64,
          .allow_const = allow_const,
          .desc0 = (flags & IndexComparisonInfo::kFastCol0Desc) != 0U,
          .desc1 = (flags & IndexComparisonInfo::kFastCol1Desc) != 0U,
          .prefix_bias = prefix_bias,
          .target0 = SqlValueAccess::Integer(kp[0]),
          .target1 = SqlValueAccess::Integer(kp[1]),
      };
    }
    if (t0 == SqlValueType::Text && (flags & IndexComparisonInfo::kFastCol0Binary) != 0U) {
      const std::string_view sv = SqlValueAccess::Text(kp[0]).bytes();
      return PreparedIndexKey{
          .kind = PreparedIndexKey::Kind::TextBinary,
          .allow_const = allow_const,
          .desc0 = (flags & IndexComparisonInfo::kFastCol0Desc) != 0U,
          .desc1 = (flags & IndexComparisonInfo::kFastCol1Desc) != 0U,
          .has_second_int64 = true,
          .prefix_bias = prefix_bias,
          .target1 = SqlValueAccess::Integer(kp[1]),
          .text = sv,
          .text_w0 = LoadBe8TextWord(sv, 0U),
          .text_w1 = sv.size() > 8U ? LoadBe8TextWord(sv, 8U) : 0U,
      };
    }
  }
  return PrepareIndexKeySlow(key, info, allow_const, prefix_bias);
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
  return TryEncodeIndexRecordStackSlow(values, pk.allow_const, buf);
}

[[nodiscard]] inline IndexTwoInt64ProbeOptions MakeTwoInt64ProbeOptions(
    const PreparedIndexKey& pk) noexcept {
  return IndexTwoInt64ProbeOptions{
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
}

[[nodiscard]] inline IndexTextProbeOptions MakeTextProbeOptions(
    const PreparedIndexKey& pk) noexcept {
  return IndexTextProbeOptions{
      .target = pk.text,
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
}

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
inline constexpr std::uint8_t kPivotStateInt64Interior = 2U;
inline constexpr std::uint8_t kPivotStateUnsupported = 3U;
inline constexpr std::uint8_t kPivotStateTextInterior = 4U;
inline constexpr std::uint8_t kPivotStateInt64Leaf = 7U;
inline constexpr std::uint8_t kPivotStateTextLeaf = 8U;

inline constexpr std::uint64_t kPivotTagInt64Interior = 0x2000000000000000ULL;
inline constexpr std::uint64_t kPivotTagTextInterior = 0x4000000000000000ULL;
inline constexpr std::uint64_t kPivotTagInt64Leaf = 0x7000000000000000ULL;
inline constexpr std::uint64_t kPivotTagTextLeaf = 0x8000000000000000ULL;

[[nodiscard]] constexpr std::uint64_t PivotHintKey(std::uint64_t hint_key, std::uint64_t tag,
                                                   bool desc0) noexcept {
  return hint_key ^ (tag | (desc0 ? 1ULL : 0ULL));
}

struct PivotHintIdentity {
  std::uint64_t key = 0U;
  std::uint32_t cell_count = 0U;
};

[[nodiscard]] inline bool MatchesPivotHint(const PageFrame::IndexPivotHint& hint,
                                           std::uint8_t state, PivotHintIdentity id) noexcept {
  return hint.state == state && hint.key == id.key && hint.cell_count == id.cell_count;
}

inline void StoreUnsupportedPivotHint(PageFrame::IndexPivotHint& hint,
                                      PivotHintIdentity id) noexcept {
  hint.key = id.key;
  hint.cell_count = static_cast<std::uint16_t>(id.cell_count);
  hint.state = kPivotStateUnsupported;
}

[[nodiscard]] constexpr std::uint64_t PreparedTextWordAt(const PreparedIndexKey& pk,
                                                         std::uint8_t prefix_len) noexcept {
  assert(prefix_len <= 8U);
  if (prefix_len == 0U) {
    return pk.text_w0;
  }
  if (prefix_len >= 8U) {
    return pk.text_w1;
  }
  const auto sh = static_cast<std::uint32_t>(prefix_len) * 8U;
  return (pk.text_w0 << sh) | (pk.text_w1 >> (64U - sh));
}

[[nodiscard]] inline bool TextMatchesPrefix(const PreparedIndexKey& pk, std::uint8_t prefix_len,
                                            std::uint64_t prefix_word) noexcept {
  return pk.text.size() >= prefix_len &&
         (prefix_len == 0U || (pk.text_w0 >> ((8U - prefix_len) * 8U)) == prefix_word);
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

struct SearchBoundsRange {
  std::uint32_t lo = 0U;
  std::uint32_t hi = 0U;
};

struct PivotCursor {
  std::uint32_t lo = 1U;
  std::uint32_t hi = 1U;
};

template <typename KeyT>
constexpr void Step15Pivots(const std::int64_t* piv, KeyT target, bool desc0,
                            PivotCursor& cur) noexcept {
  const KeyT p_lo = std::bit_cast<KeyT>(piv[cur.lo - 1U]);
  const KeyT p_hi = std::bit_cast<KeyT>(piv[cur.hi - 1U]);
  cur.lo = (cur.lo << 1U) + static_cast<std::uint32_t>(desc0 ? (p_lo > target) : (p_lo < target));
  cur.hi = (cur.hi << 1U) + static_cast<std::uint32_t>(desc0 ? (p_hi >= target) : (p_hi <= target));
}

[[nodiscard]] constexpr SearchBoundsRange RangeFrom15PivotLeaves(
    PivotCursor cur, std::uint32_t cell_count) noexcept {
  const std::uint32_t j_lo = cur.lo - 16U;
  const std::uint32_t j_hi = cur.hi - 16U;
  return SearchBoundsRange{
      .lo = j_lo == 0U ? 0U : (((j_lo * cell_count) >> 4U) + 1U),
      .hi = j_hi == 15U ? cell_count : (((j_hi + 1U) * cell_count) >> 4U),
  };
}

void NarrowTextLeafWithSamples(const PageFrame::IndexPivotHint& hint, std::uint64_t tw, bool desc0,
                               SearchBoundsRange& range) noexcept {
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

enum class Int64LeafProbeAction : std::uint8_t { FullRange, OutOfBounds, TryGuess };

[[nodiscard]] std::uint32_t ComputeInt64LeafGuessSlow(std::uint64_t delta, std::uint64_t span,
                                                      std::uint32_t n) noexcept {
  const auto guess = static_cast<std::uint32_t>(
      (static_cast<double>(delta) / static_cast<double>(span)) * static_cast<double>(n - 1U));
  return guess >= n ? (n - 1U) : guess;
}

[[nodiscard]] inline Int64LeafProbeAction PlanInt64LeafProbe(
    const PageFrame::IndexPivotHint& hint, std::int64_t target0, bool desc0, std::uint32_t n,
    std::uint32_t& guess_out, BtreePageSearchResult& oob_out) noexcept {
  const std::int64_t* const piv = hint.pivots.data();
  const std::int64_t kf = piv[0];
  const std::int64_t kl = piv[1];
  if (!desc0 ? (target0 < kf) : (target0 > kf)) {
    oob_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
    return Int64LeafProbeAction::OutOfBounds;
  }
  if (!desc0 ? (target0 > kl) : (target0 < kl)) {
    oob_out = BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
    return Int64LeafProbeAction::OutOfBounds;
  }
  const std::uint64_t span =
      desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(kl))
            : (static_cast<std::uint64_t>(kl) - static_cast<std::uint64_t>(kf));
  if (span == 0U) {
    return Int64LeafProbeAction::FullRange;
  }
  const std::uint64_t delta =
      desc0 ? (static_cast<std::uint64_t>(kf) - static_cast<std::uint64_t>(target0))
            : (static_cast<std::uint64_t>(target0) - static_cast<std::uint64_t>(kf));
  std::uint32_t guess = 0U;
  if (delta < (std::uint64_t{1} << 40U)) [[likely]] {
    const std::uint64_t num = delta * static_cast<std::uint64_t>(n - 1U);
    guess = (span <= std::numeric_limits<std::uint32_t>::max() &&
             num <= std::numeric_limits<std::uint32_t>::max())
                ? (static_cast<std::uint32_t>(num) / static_cast<std::uint32_t>(span))
                : static_cast<std::uint32_t>(num / span);
    if (guess >= n) {
      guess = n - 1U;
    }
  } else {
    guess = ComputeInt64LeafGuessSlow(delta, span, n);
  }
  guess_out = guess;
  return Int64LeafProbeAction::TryGuess;
}

[[nodiscard]] bool ProbeSameTextInt64LeafBounds(const PageFrame::IndexPivotHint& hint,
                                                const PreparedIndexKey& pk, std::uint32_t n,
                                                BtreePageSearchResult& oob_out) noexcept {
  const auto hlen = static_cast<std::size_t>(static_cast<std::uint64_t>(hint.pivots[4]) & 0xFFFFU);
  if (pk.text.size() != hlen) {
    return false;
  }
  const std::int64_t sf = hint.pivots[2];
  const std::int64_t sl = hint.pivots[3];
  if (!pk.desc1 ? (sf <= sl) : (sf >= sl)) [[likely]] {
    if (!pk.desc1 ? (pk.target1 < sf) : (pk.target1 > sf)) {
      oob_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = 1};
      return true;
    }
    if (!pk.desc1 ? (pk.target1 > sl) : (pk.target1 < sl)) {
      oob_out = BtreePageSearchResult{.cell_index = n - 1U, .insertion_index = n, .comparison = -1};
      return true;
    }
  }
  return false;
}

inline void NarrowInt64InteriorRange(const BtreePageView& view, const PageFrame* frame,
                                     std::uint64_t hint_key, const PreparedIndexKey& pk,
                                     SearchBoundsRange& range) noexcept {
  const auto n = static_cast<std::uint32_t>(view.cell_count());
  if (frame == nullptr || hint_key == 0U || n < 16U) {
    return;
  }
  PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
  const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagInt64Interior, pk.desc0),
                              .cell_count = n};
  if (!MatchesPivotHint(hint, kPivotStateInt64Interior, hid) &&
      !MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
    if (view.TryBuildIndexInt64Pivots(pk.allow_const, pk.desc0, hint.pivots)) {
      hint.key = hid.key;
      hint.cell_count = static_cast<std::uint16_t>(n);
      hint.state = kPivotStateInt64Interior;
    } else {
      StoreUnsupportedPivotHint(hint, hid);
    }
  }
  if (hint.state == kPivotStateInt64Interior) [[likely]] {
    PivotCursor cur{};
    for (int step = 0; step < 4; ++step) {
      Step15Pivots(hint.pivots.data(), pk.target0, pk.desc0, cur);
    }
    range = RangeFrom15PivotLeaves(cur, n);
  }
}

inline void EnsureIndexPivotHint(const BtreePageView& view, const PageFrame& frame,
                                 std::uint64_t hint_key, const PreparedIndexKey& pk) noexcept {
  const auto n = static_cast<std::uint32_t>(view.cell_count());
  PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
  if (pk.kind == PreparedIndexKey::Kind::TwoInt64) {
    if (view.is_leaf()) {
      if (n < 8U) {
        return;
      }
      const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagInt64Leaf, pk.desc0),
                                  .cell_count = n};
      if (!MatchesPivotHint(hint, kPivotStateInt64Leaf, hid) &&
          !MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
        IndexLeafInt64Bounds bounds{};
        if (view.TryBuildIndexInt64LeafBounds(pk.allow_const, pk.desc0, bounds)) {
          hint.key = hid.key;
          hint.cell_count = static_cast<std::uint16_t>(n);
          hint.pivots[0] = bounds.k_first;
          hint.pivots[1] = bounds.k_last;
          hint.state = kPivotStateInt64Leaf;
        } else {
          StoreUnsupportedPivotHint(hint, hid);
        }
      }
      return;
    }
    if (n < 16U) {
      return;
    }
    const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagInt64Interior, pk.desc0),
                                .cell_count = n};
    if (!MatchesPivotHint(hint, kPivotStateInt64Interior, hid) &&
        !MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
      if (view.TryBuildIndexInt64Pivots(pk.allow_const, pk.desc0, hint.pivots)) {
        hint.key = hid.key;
        hint.cell_count = static_cast<std::uint16_t>(n);
        hint.state = kPivotStateInt64Interior;
      } else {
        StoreUnsupportedPivotHint(hint, hid);
      }
    }
    return;
  }
  if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
    if (view.is_leaf()) {
      if (n < 8U) {
        return;
      }
      const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagTextLeaf, pk.desc0),
                                  .cell_count = n};
      if (!MatchesPivotHint(hint, kPivotStateTextLeaf, hid) &&
          !MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
        IndexLeafTextBounds bounds{};
        if (view.TryBuildIndexTextLeafBounds(pk.allow_const, pk.desc0, bounds)) {
          hint.key = hid.key;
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
          hint.state = kPivotStateTextLeaf;
        } else {
          StoreUnsupportedPivotHint(hint, hid);
        }
      }
      return;
    }
    if (n < 16U) {
      return;
    }
    const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagTextInterior, pk.desc0),
                                .cell_count = n};
    if (!MatchesPivotHint(hint, kPivotStateTextInterior, hid) &&
        !MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
      IndexTextPivotBuildResult built{};
      if (view.TryBuildIndexTextPivots(pk.allow_const, pk.desc0, built)) {
        hint.key = hid.key;
        hint.prefix_word = built.prefix_word;
        hint.pivots = built.pivots;
        hint.cell_count = static_cast<std::uint16_t>(n);
        hint.prefix_len = built.prefix_len;
        hint.state = kPivotStateTextInterior;
      } else {
        StoreUnsupportedPivotHint(hint, hid);
      }
    }
  }
}
#endif

struct DeleteIndexLeafCellSizeRequest {
  const PageFrame* peek = nullptr;
  ByteView ro{};
  PageNumber cur_page{};
  const BtreePageGeometry* geom = nullptr;
  std::uint64_t hint_key = 0U;
  std::size_t cell_index = 0U;
  std::size_t cell_offset = 0U;
  std::size_t expected_fields = 0U;
};

[[nodiscard]] bool TryDeleteIndexLeafCellSizeFallback(const DeleteIndexLeafCellSizeRequest& req,
                                                      std::size_t& cell_size_out) noexcept {
  const PageFrame::HeaderHint& h = req.peek->header_hint();
  if (h.key != req.hint_key) [[unlikely]] {
    return false;
  }
  const BtreePageView page_view =
      BtreePageView::FromCachedHeader(req.ro, req.cur_page, *req.geom, h.word0, h.word1);
  ByteView local_payload{};
  if (!page_view.TryDecodeLeafLocalCell(req.cell_index, local_payload)) {
    return false;
  }
  std::size_t field_count = 0U;
  if (!TryCountLocalRecordFields(local_payload, field_count) ||
      field_count != req.expected_fields) {
    return false;
  }
  const std::size_t usable_size = req.geom->usable_size().value();
  const std::size_t cell_end =
      static_cast<std::size_t>(local_payload.data() - req.ro.data()) + local_payload.size();
  if (cell_end < req.cell_offset || cell_end > usable_size) {
    return false;
  }
  cell_size_out = std::max<std::size_t>(4U, cell_end - req.cell_offset);
  return true;
}

}  // namespace

ByteView TryEncodeIndexRecordStack(std::span<const SqlValue> values, bool allow_const,
                                   std::array<std::byte, 256>& buf) noexcept {
  return TryEncodeIndexRecordStackSlow(values, allow_const, buf);
}

struct BtreeWriterCore::IndexFastOps {
  using StatusKind = IndexBtreeWriter::FastMutationStatus;

  struct FallbackSearchRequest {
    const PageFrame* peek = nullptr;
    PageNumber cur_page{};
    BtreePageGeometry geom;
    std::uint64_t hint_key = 0U;
    std::size_t depth = 0U;
    bool allow_empty_root_not_found = false;
    const PreparedIndexKey* prepared_key = nullptr;
    std::span<const SqlValue> values;
    std::span<const IndexColumnOrder> columns;
  };

  struct FallbackSearchResult {
    BtreePageSearchResult search{};
    bool is_leaf = false;
    std::size_t cell_count = 0U;
    std::size_t content_offset = 0U;
    std::size_t first_fb = 0U;
    std::size_t fragments = 0U;
    std::size_t ptr_array_off = 0U;
    bool has_rightmost = false;
    PageNumber rightmost_child{};
    std::optional<std::size_t> cached_free;
    bool empty_root_not_found = false;
  };

  struct UniqueCheckRequest {
    const PageFrame* peek = nullptr;
    ByteView ro;
    PageNumber cur_page{};
    BtreePageGeometry geom;
    std::size_t depth = 0U;
    std::size_t cell_count = 0U;
    std::size_t insertion_index = 0U;
    std::size_t unique_key_count = 0U;
    std::span<const SqlValue> values;
    std::span<const IndexColumnOrder> columns;
  };

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  [[nodiscard]] static inline bool TrySearchCachedIndexPageRaw(
      const RawIndexPageView& raw_page, const PreparedIndexKey& pk, const PageFrame& frame,
      std::uint64_t hint_key, BtreePageSearchResult& result_out) noexcept {
    const auto n = static_cast<std::uint32_t>(raw_page.cell_count);
    if (n == 0U) {
      result_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
      return true;
    }
    if (pk.kind == PreparedIndexKey::Kind::TwoInt64) [[likely]] {
      const IndexTwoInt64ProbeOptions opts = MakeTwoInt64ProbeOptions(pk);
      if (raw_page.is_leaf) {
        if (n >= 8U) [[likely]] {
          const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
          const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagInt64Leaf, pk.desc0),
                                      .cell_count = n};
          if (MatchesPivotHint(hint, kPivotStateInt64Leaf, hid)) [[likely]] {
            std::uint32_t guess = 0U;
            const Int64LeafProbeAction action =
                PlanInt64LeafProbe(hint, pk.target0, pk.desc0, n, guess, result_out);
            if (action == Int64LeafProbeAction::OutOfBounds) {
              return true;
            }
            if (action == Int64LeafProbeAction::TryGuess &&
                BtreePageView::TrySearchRawIndexTwoInt64WithGuess(raw_page, opts, guess,
                                                                  result_out)) {
              return true;
            }
          } else if (!MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
            return false;
          }
        }
        return BtreePageView::TrySearchRawIndexTwoInt64Range(raw_page, opts, 0U, n, result_out);
      }
      SearchBoundsRange range{.lo = 0U, .hi = n};
      if (n >= 16U) [[likely]] {
        const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
        const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagInt64Interior, pk.desc0),
                                    .cell_count = n};
        if (MatchesPivotHint(hint, kPivotStateInt64Interior, hid)) [[likely]] {
          PivotCursor cur{};
          for (int step = 0; step < 4; ++step) {
            Step15Pivots(hint.pivots.data(), pk.target0, pk.desc0, cur);
          }
          range = RangeFrom15PivotLeaves(cur, n);
        } else if (!MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
          return false;
        }
      }
      return BtreePageView::TrySearchRawIndexTwoInt64Range(raw_page, opts, range.lo, range.hi,
                                                           result_out);
    }
    if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
      const IndexTextProbeOptions opts = MakeTextProbeOptions(pk);
      SearchBoundsRange range{.lo = 0U, .hi = n};
      if (raw_page.is_leaf) {
        if (n >= 8U) [[likely]] {
          const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
          const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagTextLeaf, pk.desc0),
                                      .cell_count = n};
          if (MatchesPivotHint(hint, kPivotStateTextLeaf, hid)) [[likely]] {
            if (pk.text.size() >= hint.prefix_len) [[likely]] {
              const std::uint64_t tp =
                  hint.prefix_len == 0U ? 0U : (pk.text_w0 >> ((8U - hint.prefix_len) * 8U));
              if (tp != hint.prefix_word) {
                result_out =
                    (!pk.desc0 ? (tp < hint.prefix_word) : (tp > hint.prefix_word))
                        ? BtreePageSearchResult{.cell_index = 0U,
                                                .insertion_index = 0U,
                                                .comparison = 1}
                        : BtreePageSearchResult{
                              .cell_index = n - 1U, .insertion_index = n, .comparison = -1};
                return true;
              }
              const std::int64_t* const piv = hint.pivots.data();
              const std::uint64_t tw = PreparedTextWordAt(pk, hint.prefix_len);
              const auto wf = std::bit_cast<std::uint64_t>(piv[0]);
              const auto wl = std::bit_cast<std::uint64_t>(piv[1]);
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
              if (wf != wl && piv[9] != 0) [[likely]] {
                NarrowTextLeafWithSamples(hint, tw, pk.desc0, range);
              } else if (pk.prefix_bias == 0 && wf == wl && pk.has_second_int64 &&
                         !pk.has_third_int64 && piv[9] == 0 && piv[4] != 0 &&
                         ProbeSameTextInt64LeafBounds(hint, pk, n, result_out)) {
                return true;
              }
            }
          } else if (!MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
            return false;
          }
        }
        return BtreePageView::TrySearchRawIndexTextBinaryRange(raw_page, opts, range.lo, range.hi,
                                                               result_out);
      }
      if (n >= 16U) {
        const PageFrame::IndexPivotHint& hint = frame.index_pivot_hint();
        const PivotHintIdentity hid{.key = PivotHintKey(hint_key, kPivotTagTextInterior, pk.desc0),
                                    .cell_count = n};
        if (MatchesPivotHint(hint, kPivotStateTextInterior, hid)) [[likely]] {
          if (TextMatchesPrefix(pk, hint.prefix_len, hint.prefix_word)) [[likely]] {
            const std::uint64_t tw = PreparedTextWordAt(pk, hint.prefix_len);
            PivotCursor cur{};
            for (int step = 0; step < 4; ++step) {
              Step15Pivots(hint.pivots.data(), tw, pk.desc0, cur);
            }
            range = RangeFrom15PivotLeaves(cur, n);
          }
        } else if (!MatchesPivotHint(hint, kPivotStateUnsupported, hid)) {
          return false;
        }
      }
      return BtreePageView::TrySearchRawIndexTextBinaryRange(raw_page, opts, range.lo, range.hi,
                                                             result_out);
    }
    return false;
  }
#endif

  [[nodiscard]] static bool TrySearchIndexPagePrepared(
      const BtreePageView& view, [[maybe_unused]] PageNumber cur_page,
      [[maybe_unused]] const BtreePageGeometry& geom, const PreparedIndexKey& pk,
      std::span<const SqlValue> key, std::span<const IndexColumnOrder> columns,
      RecordCodecOptions record_options, BtreePageSearchResult& result_out,
      [[maybe_unused]] const PageFrame* frame, [[maybe_unused]] std::uint64_t hint_key) noexcept {
    const auto n = static_cast<std::uint32_t>(view.cell_count());
    if (n == 0U) {
      result_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
      return true;
    }
    if (pk.kind == PreparedIndexKey::Kind::TwoInt64 ||
        pk.kind == PreparedIndexKey::Kind::TextBinary) [[likely]] {
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (frame != nullptr && hint_key != 0U) [[likely]] {
        EnsureIndexPivotHint(view, *frame, hint_key, pk);
        const bool is_leaf = view.is_leaf();
        const RawIndexPageView raw_page{
            .page = frame->bytes(),
            .cell_pointer_array_offset =
                (cur_page == PageNumber{1} ? 100U : 0U) + (is_leaf ? 8U : 12U),
            .cell_count = n,
            .cell_content_offset = view.cell_content_offset().value(),
            .usable_size = geom.usable_size().value(),
            .max_local = geom.maximum_index_local_payload().value(),
            .locking_page = geom.locking_page().value(),
            .is_leaf = is_leaf,
        };
        if (TrySearchCachedIndexPageRaw(raw_page, pk, *frame, hint_key, result_out)) {
          return true;
        }
      } else
#endif
          if (pk.kind == PreparedIndexKey::Kind::TwoInt64) {
        if (view.TrySearchIndexTwoInt64Range(MakeTwoInt64ProbeOptions(pk), 0U, n, result_out)) {
          return true;
        }
      } else if (view.TrySearchIndexTextBinaryRange(MakeTextProbeOptions(pk), 0U, n, result_out)) {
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
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
        SearchBoundsRange range{.lo = 0U, .hi = n};
        if (!view.is_leaf()) {
          NarrowInt64InteriorRange(view, frame, hint_key, pk, range);
        }
        if (view.TrySearchIndexInt64Range(probe_options, range.lo, range.hi, result_out)) {
          return true;
        }
#else
        if (view.TrySearchIndexInt64Range(probe_options, 0U, n, result_out)) {
          return true;
        }
#endif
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

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
  [[nodiscard]] static bool VerifyLastIndexLeaf(const BtreeWriterCore& core, PageNumber root_page,
                                                const BtreePageGeometry& geom,
                                                const PreparedIndexKey& pk,
                                                const PageCache* fast_cache,
                                                std::uint32_t page_count,
                                                const FastRootEntry& entry, PageNumber& leaf_out,
                                                PageCache::BorrowableSlot* slot_out) noexcept {
    if (entry.last_index_write_generation != core.pager_->write_transaction_generation()) {
      return false;
    }
    const PageNumber lp = entry.last_index_leaf;
    if (lp.value() == 0U || lp == root_page || lp.value() > page_count ||
        lp == geom.locking_page()) {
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
    const bool is_text = (pk.kind == PreparedIndexKey::Kind::TextBinary);
    const std::uint8_t expected_state = is_text ? kPivotStateTextLeaf : kPivotStateInt64Leaf;
    const PivotHintIdentity hid{
        .key = PivotHintKey(hkey, is_text ? kPivotTagTextLeaf : kPivotTagInt64Leaf, pk.desc0),
        .cell_count = n};
    const PageFrame::IndexPivotHint& lh = peek->index_pivot_hint();
    if (!MatchesPivotHint(lh, expected_state, hid) || lh.pivots[0] != entry.last_index_k_first ||
        lh.pivots[1] != entry.last_index_k_last) {
      return false;
    }
    if (is_text && (lh.prefix_len != entry.last_index_prefix_len ||
                    lh.prefix_word != entry.last_index_prefix_word)) {
      return false;
    }
    leaf_out = lp;
    if (slot_out != nullptr) {
      *slot_out = slot;
    }
    return true;
  }

  [[nodiscard]] static inline bool TryMatchLastIndexLeaf(
      const BtreeWriterCore& core, PageNumber root_page, const BtreePageGeometry& geom,
      const PreparedIndexKey& pk, const PageCache* fast_cache, std::uint32_t page_count,
      const FastRootEntry* entry, PageNumber& leaf_out,
      PageCache::BorrowableSlot* slot_out) noexcept {
    if (fast_cache == nullptr || entry == nullptr || !entry->last_index_leaf_valid ||
        entry->last_index_desc0 != pk.desc0) {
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
      return VerifyLastIndexLeaf(core, root_page, geom, pk, fast_cache, page_count, *entry,
                                 leaf_out, slot_out);
    }
    if (pk.kind == PreparedIndexKey::Kind::TextBinary) {
      if (entry->last_index_kind != 2U) {
        return false;
      }
      const std::uint8_t plen = entry->last_index_prefix_len;
      if (!TextMatchesPrefix(pk, plen, entry->last_index_prefix_word)) [[likely]] {
        return false;
      }
      const std::uint64_t tw = PreparedTextWordAt(pk, plen);
      const auto wf = std::bit_cast<std::uint64_t>(entry->last_index_k_first);
      const auto wl = std::bit_cast<std::uint64_t>(entry->last_index_k_last);
      if (!pk.desc0 ? !(tw > wf && tw < wl) : !(tw < wf && tw > wl)) [[likely]] {
        return false;
      }
      return VerifyLastIndexLeaf(core, root_page, geom, pk, fast_cache, page_count, *entry,
                                 leaf_out, slot_out);
    }
    return false;
  }

  static inline void RecordLastIndexLeaf(const BtreeWriterCore& core, PageNumber root_page,
                                         const FastRootEntry* entry, PageNumber leaf_page,
                                         const PageFrame::IndexPivotHint& leaf_hint,
                                         bool desc0) noexcept {
    if (leaf_page == root_page || entry == nullptr) {
      return;
    }
    const std::int64_t* const piv = leaf_hint.pivots.data();
    entry->last_index_leaf = leaf_page;
    entry->last_index_k_first = piv[0];
    entry->last_index_k_last = piv[1];
    entry->last_index_write_generation = core.pager_->write_transaction_generation();
    entry->last_index_desc0 = desc0;
    if (leaf_hint.state == kPivotStateTextLeaf) {
      entry->last_index_prefix_len = leaf_hint.prefix_len;
      entry->last_index_prefix_word = leaf_hint.prefix_word;
      entry->last_index_kind = 2U;
    } else {
      entry->last_index_kind = 1U;
    }
    entry->last_index_leaf_valid = true;
  }
#endif

  [[nodiscard]] static bool TrySearchIndexPageFallback(const BtreeWriterCore& core,
                                                       const FallbackSearchRequest& req,
                                                       FallbackSearchResult& out) noexcept {
    out = FallbackSearchResult{};
    std::optional<BtreePageView> view;
    std::uint64_t parsed_hkey = req.hint_key;
    if (!TryParseCachedPage(*req.peek, req.cur_page, req.geom, view, &out.cached_free,
                            &parsed_hkey)) {
      auto parsed = ParseCachedPage(*req.peek, req.cur_page, req.geom);
      if (!parsed.has_value()) {
        return false;
      }
      view.emplace(*parsed);
    }
    if (!view.has_value()) {
      return false;
    }
    const BtreePageView& page_view = *view;
    if (page_view.is_table()) {
      return false;
    }
    out.is_leaf = page_view.is_leaf();
    out.cell_count = page_view.cell_count();
    if (out.cell_count == 0U) {
      if (req.allow_empty_root_not_found && req.depth == 0U && out.is_leaf) {
        out.empty_root_not_found = true;
        return true;
      }
      if (!out.is_leaf || req.depth != 0U) {
        return false;
      }
    }
    if (!TrySearchIndexPagePrepared(page_view, req.cur_page, req.geom, *req.prepared_key,
                                    req.values, req.columns, core.record_options_, out.search,
                                    req.peek, req.hint_key)) {
      return false;
    }
    out.content_offset = page_view.cell_content_offset().value();
    out.first_fb = page_view.first_freeblock();
    out.fragments = page_view.fragmented_free_bytes().value();
    out.ptr_array_off = (req.cur_page == PageNumber{1} ? 100U : 0U) + (out.is_leaf ? 8U : 12U);
    if (const auto rm = page_view.rightmost_child(); rm.has_value()) {
      out.has_rightmost = true;
      out.rightmost_child = *rm;
    } else {
      out.has_rightmost = false;
    }
    return true;
  }

  [[nodiscard]] static StatusKind CheckUniqueNeighbors(const BtreeWriterCore& core,
                                                       const UniqueCheckRequest& req) noexcept {
    const std::span<const SqlValue> key_prefix = req.values.first(req.unique_key_count);
    const bool has_null = std::ranges::any_of(
        key_prefix, [](const SqlValue& v) noexcept { return v.type() == SqlValueType::Null; });
    if (has_null) {
      return StatusKind::Done;
    }
    const bool is_root = (req.depth == 0U);
    if (!is_root && (req.insertion_index == 0U || req.insertion_index == req.cell_count)) {
      return StatusKind::Fallback;
    }
    const PageFrame::HeaderHint& h = req.peek->header_hint();
    std::optional<BtreePageView> view;
    if (h.key == BtreePageView::HeaderHintKey(req.cur_page, req.geom)) [[likely]] {
      view.emplace(
          BtreePageView::FromCachedHeader(req.ro, req.cur_page, req.geom, h.word0, h.word1));
    } else {
      auto parsed = ParseCachedPage(*req.peek, req.cur_page, req.geom);
      if (!parsed.has_value()) {
        return StatusKind::Fallback;
      }
      view.emplace(*parsed);
    }
    const BtreePageView& page_view = *view;
    const auto check_neighbor = [&](std::size_t idx) noexcept -> StatusKind {
      ByteView neighbor_local{};
      if (!page_view.TryDecodeIndexLocalCell(idx, neighbor_local)) {
        return StatusKind::Fallback;
      }
      auto cmp = CompareEncodedIndexRecord(neighbor_local, key_prefix, req.columns,
                                           EqualPrefixResult::Equivalent, core.record_options_);
      if (!cmp.has_value()) {
        return StatusKind::Fallback;
      }
      return cmp->ordering == std::weak_ordering::equivalent ? StatusKind::Duplicate
                                                             : StatusKind::Done;
    };
    if (req.insertion_index > 0U) {
      const StatusKind st = check_neighbor(req.insertion_index - 1U);
      if (st != StatusKind::Done) {
        return st;
      }
    }
    if (req.insertion_index < req.cell_count) {
      const StatusKind st = check_neighbor(req.insertion_index);
      if (st != StatusKind::Done) {
        return st;
      }
    }
    return StatusKind::Done;
  }

  struct FastIndexLeafContext {
    BtreeWriterCore& core;
    PageNumber root_page;
    const BtreePageGeometry& geom;
    const PreparedIndexKey& prepared_key;
    ByteView record;
    std::span<const SqlValue> values;
    std::span<const IndexColumnOrder> columns;
    std::optional<std::size_t> unique_key_count;
    const FastRootEntry* root_entry;
    PageNumber cur_page;
    PageCache::BorrowableSlot cur_slot;
    const PageFrame* peek;
    ByteView ro;
    std::uint64_t hint_key;
    std::size_t depth;
    std::size_t usable_size;
    std::size_t max_index_local;
    std::size_t hdr;
    std::size_t pointer_end;
    std::size_t cell_count;
    std::size_t content_offset;
    std::size_t first_fb;
    std::size_t fragments;
    std::optional<std::size_t> cached_free;
    BtreePageSearchResult search;
  };

  [[nodiscard]] static StatusKind ApplyFastIndexLeafInsert(
      const FastIndexLeafContext& ctx) noexcept {
    const BtreeWriterCore& core = ctx.core;
    const BtreePageGeometry& geom = ctx.geom;
    const ByteView record = ctx.record;
    const std::span<const SqlValue> values = ctx.values;
    const std::span<const IndexColumnOrder> columns = ctx.columns;
    const std::optional<std::size_t> unique_key_count = ctx.unique_key_count;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    const PageNumber root_page = ctx.root_page;
    const PreparedIndexKey& prepared_key = ctx.prepared_key;
    const FastRootEntry* const root_entry = ctx.root_entry;
#endif
    const PageNumber cur_page = ctx.cur_page;
    const PageCache::BorrowableSlot cur_slot = ctx.cur_slot;
    const PageFrame* const peek = ctx.peek;
    const ByteView ro = ctx.ro;
    const std::uint64_t hint_key = ctx.hint_key;
    const std::size_t depth = ctx.depth;
    const std::size_t usable_size = ctx.usable_size;
    const std::size_t hdr = ctx.hdr;
    const std::size_t pointer_end = ctx.pointer_end;
    const std::size_t cell_count = ctx.cell_count;
    const std::size_t content_offset = ctx.content_offset;
    const std::size_t first_fb = ctx.first_fb;
    const std::size_t fragments = ctx.fragments;
    const std::optional<std::size_t> cached_free = ctx.cached_free;
    const BtreePageSearchResult search = ctx.search;
    if (search.comparison == 0) {
      if (unique_key_count.has_value() && *unique_key_count == values.size() &&
          !std::ranges::any_of(
              values, [](const SqlValue& v) noexcept { return v.type() == SqlValueType::Null; })) {
        return StatusKind::Duplicate;
      }
      return StatusKind::Fallback;
    }
    if (unique_key_count.has_value() && *unique_key_count < values.size()) {
      const StatusKind ust =
          CheckUniqueNeighbors(core, UniqueCheckRequest{
                                         .peek = peek,
                                         .ro = ro,
                                         .cur_page = cur_page,
                                         .geom = geom,
                                         .depth = depth,
                                         .cell_count = cell_count,
                                         .insertion_index = search.insertion_index,
                                         .unique_key_count = *unique_key_count,
                                         .values = values,
                                         .columns = columns,
                                     });
      if (ust != StatusKind::Done) {
        return ust;
      }
    }
    const std::size_t rec_size = record.size();
    const std::size_t payload_vlen =
        rec_size < 0x80U ? 1U : (rec_size < 0x4000U ? 2U : (rec_size < 0x200000U ? 3U : 4U));
    const std::size_t unpadded = payload_vlen + rec_size;
    const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;
    std::optional<std::size_t> updated_free =
        (cached_free.has_value() && *cached_free >= cell_size + 2U)
            ? std::optional<std::size_t>{*cached_free - (cell_size + 2U)}
            : std::nullopt;
    std::size_t new_offset = 0U;
    std::size_t updated_content_offset = 0U;
    std::size_t updated_first_fb = first_fb;
    std::size_t updated_fragments = fragments;
    enum class FastAllocKind : std::uint8_t {
      BumpUnallocated,
      HeadUnlink,
      HeadShrink,
      Planned,
    };
    FastAllocKind alloc_kind = FastAllocKind::Planned;
    std::size_t head_patch_val = 0U;
    bool head_update_frags = false;
    LeafAllocPlan alloc{};
    if (first_fb == 0U) {
      if (content_offset >= pointer_end && cell_size + 2U <= content_offset - pointer_end)
          [[likely]] {
        alloc_kind = FastAllocKind::BumpUnallocated;
        new_offset = content_offset - cell_size;
        updated_content_offset = new_offset;
        updated_free = (content_offset - pointer_end) + updated_fragments - (cell_size + 2U);
      }
    } else if (content_offset >= pointer_end + 2U && first_fb >= content_offset &&
               first_fb <= usable_size - 4U) [[likely]] {
      std::uint32_t fb_hdr = 0U;
      std::memcpy(&fb_hdr, ro.data() + first_fb, sizeof(fb_hdr));
      if constexpr (std::endian::native == std::endian::little) {
        fb_hdr = std::byteswap(fb_hdr);
      }
      const std::size_t fb_next = fb_hdr >> 16U;
      const std::size_t fb_size = fb_hdr & 0xFFFFU;
      if (fb_size >= cell_size && fb_size <= usable_size - first_fb &&
          (fb_next == 0U || (fb_next >= first_fb + fb_size + 4U && fb_next <= usable_size - 4U)))
          [[likely]] {
        const std::size_t excess = fb_size - cell_size;
        if (excess >= 4U) {
          alloc_kind = FastAllocKind::HeadShrink;
          new_offset = first_fb + excess;
          updated_content_offset = content_offset;
          head_patch_val = excess;
        } else if (updated_fragments <= 57U) {
          alloc_kind = FastAllocKind::HeadUnlink;
          new_offset = first_fb;
          updated_content_offset = content_offset;
          updated_first_fb = fb_next;
          updated_fragments += excess;
          head_patch_val = fb_next;
          head_update_frags = (excess != 0U);
        }
      }
    }
    if (alloc_kind == FastAllocKind::Planned) {
      if (!PlanLeafAllocateSpace(ro,
                                 LeafAllocRequest{
                                     .header_offset = hdr,
                                     .usable_size = usable_size,
                                     .cell_count = cell_count,
                                     .cell_size = cell_size,
                                     .adding_cell = true,
                                 },
                                 alloc)) {
        return StatusKind::Fallback;
      }
      new_offset = alloc.alloc_offset;
      updated_content_offset = alloc.updated_content_offset;
      updated_first_fb = alloc.updated_first_freeblock;
      updated_fragments = alloc.updated_fragments;
    }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    bool keep_leaf_bounds = false;
    PageFrame::IndexPivotHint& leaf_hint = peek->index_pivot_hint();
    if (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64) {
      const PivotHintIdentity hid{
          .key = PivotHintKey(hint_key, kPivotTagInt64Leaf, prepared_key.desc0),
          .cell_count = static_cast<std::uint32_t>(cell_count)};
      keep_leaf_bounds = MatchesPivotHint(leaf_hint, kPivotStateInt64Leaf, hid);
    } else if (prepared_key.kind == PreparedIndexKey::Kind::TextBinary) {
      const PivotHintIdentity hid{
          .key = PivotHintKey(hint_key, kPivotTagTextLeaf, prepared_key.desc0),
          .cell_count = static_cast<std::uint32_t>(cell_count)};
      if (MatchesPivotHint(leaf_hint, kPivotStateTextLeaf, hid)) {
        const bool interior_insert =
            search.insertion_index > 0U && search.insertion_index < cell_count;
        keep_leaf_bounds = interior_insert || TextMatchesPrefix(prepared_key, leaf_hint.prefix_len,
                                                                leaf_hint.prefix_word);
      }
    }
#else
    constexpr bool keep_leaf_bounds = false;
#endif
    const MutableByteView writable = core.pager_->TryBorrowUnpinnedWritableSlot(
        cur_slot, cur_page,
        keep_leaf_bounds ? Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot
                         : Pager::UnpinnedWritableHintPolicy::PreserveHeader);
    if (writable.empty()) {
      return StatusKind::Fallback;
    }
    std::byte* const dst = writable.data();
    if (alloc_kind == FastAllocKind::BumpUnallocated) {
      StoreBe16Unchecked(dst + hdr + 5U,
                         static_cast<std::uint16_t>(new_offset == 65536U ? 0U : new_offset));
    } else if (alloc_kind == FastAllocKind::HeadUnlink) {
      StoreBe16Unchecked(dst + hdr + 1U, static_cast<std::uint16_t>(head_patch_val));
      if (head_update_frags) {
        dst[hdr + 7U] = static_cast<std::byte>(updated_fragments);
      }
    } else if (alloc_kind == FastAllocKind::HeadShrink) {
      StoreBe16Unchecked(dst + first_fb + 2U, static_cast<std::uint16_t>(head_patch_val));
    } else {
      ApplyLeafAllocateSpace(writable, hdr, alloc);
    }
    if (payload_vlen == 1U) [[likely]] {
      dst[new_offset] = static_cast<std::byte>(rec_size);
    } else {
      const auto enc =
          EncodeSqliteVarint(rec_size, MutableByteView{dst + new_offset, payload_vlen});
      assert(enc.has_value() && enc->value() == payload_vlen);
      (void)enc;
    }
    CopySmallCellBytes(dst + new_offset + payload_vlen, record.data(), rec_size);
    if (unpadded < cell_size) {
      std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
    }
    const std::size_t ptr_off = hdr + 8U + (search.insertion_index * 2U);
    if (search.insertion_index < cell_count) {
      std::memmove(dst + static_cast<std::ptrdiff_t>(ptr_off + 2U),
                   dst + static_cast<std::ptrdiff_t>(ptr_off),
                   2U * (cell_count - search.insertion_index));
    }
    StoreBe16Unchecked(dst + ptr_off, static_cast<std::uint16_t>(new_offset));
    StoreBe16Unchecked(dst + hdr + 3U, static_cast<std::uint16_t>(cell_count + 1U));
    UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, cell_count + 1U,
                                updated_content_offset, updated_first_fb, updated_fragments,
                                updated_free);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (keep_leaf_bounds) [[likely]] {
      std::int64_t* const piv = leaf_hint.pivots.data();
      if (leaf_hint.state == kPivotStateInt64Leaf) {
        if (search.insertion_index == 0U) {
          piv[0] = prepared_key.target0;
        } else if (search.insertion_index == cell_count) {
          piv[1] = prepared_key.target0;
        }
        RecordLastIndexLeaf(core, root_page, root_entry, cur_page, leaf_hint, prepared_key.desc0);
      } else if (leaf_hint.state == kPivotStateTextLeaf) {
        const std::uint64_t inserted_w = PreparedTextWordAt(prepared_key, leaf_hint.prefix_len);
        if (search.insertion_index == 0U) {
          piv[0] = std::bit_cast<std::int64_t>(inserted_w);
        } else if (search.insertion_index == cell_count) {
          piv[1] = std::bit_cast<std::int64_t>(inserted_w);
        }
        if (piv[9] != 0) [[likely]] {
          UpdateTextLeafSamplesOnInsert(leaf_hint, search.insertion_index);
        } else if (piv[4] != 0) {
          const auto hlen = static_cast<std::size_t>(static_cast<std::uint64_t>(piv[4]) & 0xFFFFU);
          const bool same_text =
              prepared_key.has_second_int64 && !prepared_key.has_third_int64 &&
              prepared_key.text.size() == hlen &&
              inserted_w == std::bit_cast<std::uint64_t>(piv[0]) &&
              TextMatchesPrefix(prepared_key, leaf_hint.prefix_len, leaf_hint.prefix_word);
          if (!same_text) {
            piv[4] = 0;
          } else if (search.insertion_index == 0U) {
            piv[2] = prepared_key.target1;
          } else if (search.insertion_index == cell_count) {
            piv[3] = prepared_key.target1;
          }
        }
        RecordLastIndexLeaf(core, root_page, root_entry, cur_page, leaf_hint, prepared_key.desc0);
      }
      leaf_hint.cell_count = static_cast<std::uint16_t>(cell_count + 1U);
    }
#endif
    return StatusKind::Done;
  }

  [[nodiscard]] static StatusKind ApplyFastIndexLeafDelete(
      const FastIndexLeafContext& ctx) noexcept {
    const BtreeWriterCore& core = ctx.core;
    const BtreePageGeometry& geom = ctx.geom;
    const std::span<const SqlValue> values = ctx.values;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    const PageNumber root_page = ctx.root_page;
    const PreparedIndexKey& prepared_key = ctx.prepared_key;
    const FastRootEntry* const root_entry = ctx.root_entry;
#endif
    const PageNumber cur_page = ctx.cur_page;
    const PageCache::BorrowableSlot cur_slot = ctx.cur_slot;
    const PageFrame* const peek = ctx.peek;
    const ByteView ro = ctx.ro;
    const std::uint64_t hint_key = ctx.hint_key;
    const std::size_t depth = ctx.depth;
    const std::size_t usable_size = ctx.usable_size;
    const std::size_t max_index_local = ctx.max_index_local;
    const std::size_t hdr = ctx.hdr;
    const std::size_t pointer_end = ctx.pointer_end;
    const std::size_t cell_count = ctx.cell_count;
    const std::size_t content_offset = ctx.content_offset;
    const std::size_t first_fb = ctx.first_fb;
    const std::size_t fragments = ctx.fragments;
    const std::optional<std::size_t> cached_free = ctx.cached_free;
    const BtreePageSearchResult search = ctx.search;
    if (search.comparison != 0) {
      return StatusKind::NotFound;
    }
    const std::size_t ptr_off = hdr + 8U + (search.cell_index * 2U);
    if (ptr_off + 2U > ro.size()) {
      return StatusKind::Fallback;
    }
    const std::size_t cell_offset = LoadBe16Unchecked(ro.data() + ptr_off);
    std::size_t cell_size = 0U;
    bool fast_cell_ok = false;
    if (values.size() == 2U && cell_offset >= content_offset && cell_offset + 4U <= usable_size)
        [[likely]] {
      const std::byte* const cp = ro.data() + cell_offset;
      const auto ps = std::to_integer<std::uint8_t>(cp[0]);
      if (ps < 0x80U && ps >= 3U && ps <= max_index_local && cell_offset + 1U + ps <= usable_size &&
          std::to_integer<std::uint8_t>(cp[1]) == 3U &&
          std::to_integer<std::uint8_t>(cp[2]) < 0x80U &&
          std::to_integer<std::uint8_t>(cp[3]) < 0x80U) [[likely]] {
        cell_size = std::max<std::size_t>(4U, 1U + static_cast<std::size_t>(ps));
        fast_cell_ok = true;
      }
    }
    if (!fast_cell_ok && !TryDeleteIndexLeafCellSizeFallback(
                             DeleteIndexLeafCellSizeRequest{
                                 .peek = peek,
                                 .ro = ro,
                                 .cur_page = cur_page,
                                 .geom = &geom,
                                 .hint_key = hint_key,
                                 .cell_index = search.cell_index,
                                 .cell_offset = cell_offset,
                                 .expected_fields = values.size(),
                             },
                             cell_size)) {
      return StatusKind::Fallback;
    }
    LeafFreeSpacePlan plan{};
    bool fast_free_ready = false;
    if (cached_free.has_value() && cell_count > 1U && content_offset >= pointer_end &&
        content_offset <= usable_size && cell_size >= 4U && cell_offset >= content_offset &&
        cell_offset <= usable_size - 4U && cell_size <= usable_size - cell_offset) [[likely]] {
      const std::size_t new_free = *cached_free + cell_size + 2U;
      if (depth == 0U || new_free * 3U <= usable_size * 2U) [[likely]] {
        if (first_fb == 0U) {
          const std::size_t end = cell_offset + cell_size;
          const bool merges = (cell_offset == content_offset);
          plan = LeafFreeSpacePlan{
              .start = cell_offset,
              .end = end,
              .prev_link = hdr + 1U,
              .next_link = 0U,
              .new_fragments = fragments,
              .new_free_bytes = new_free,
              .content_offset = content_offset,
              .updated_content_offset = merges ? end : content_offset,
              .updated_first_freeblock = merges ? 0U : cell_offset,
              .cell_count = cell_count,
              .coalesced_with_prev = false,
              .merges_into_content = merges,
              .empties_root = false,
          };
          fast_free_ready = true;
        } else if (cell_offset + cell_size <= first_fb && first_fb >= content_offset &&
                   first_fb <= usable_size - 4U) {
          std::uint32_t fb_hdr = 0U;
          std::memcpy(&fb_hdr, ro.data() + first_fb, sizeof(fb_hdr));
          if constexpr (std::endian::native == std::endian::little) {
            fb_hdr = std::byteswap(fb_hdr);
          }
          const std::size_t fb_next = fb_hdr >> 16U;
          const std::size_t fb_size = fb_hdr & 0xFFFFU;
          if (fb_size >= 4U && fb_size <= usable_size - first_fb &&
              (fb_next == 0U ||
               (fb_next >= first_fb + fb_size + 4U && fb_next <= usable_size - 4U))) [[likely]] {
            std::size_t end = cell_offset + cell_size;
            std::size_t frags = 0U;
            std::size_t final_next = first_fb;
            if (end + 3U >= first_fb) {
              frags = first_fb - end;
              end = first_fb + fb_size;
              final_next = fb_next;
            }
            if (frags <= fragments) [[likely]] {
              const bool merges = (cell_offset == content_offset);
              plan = LeafFreeSpacePlan{
                  .start = cell_offset,
                  .end = end,
                  .prev_link = hdr + 1U,
                  .next_link = final_next,
                  .new_fragments = fragments - frags,
                  .new_free_bytes = new_free,
                  .content_offset = content_offset,
                  .updated_content_offset = merges ? end : content_offset,
                  .updated_first_freeblock = merges ? final_next : cell_offset,
                  .cell_count = cell_count,
                  .coalesced_with_prev = false,
                  .merges_into_content = merges,
                  .empties_root = false,
              };
              fast_free_ready = true;
            }
          }
        }
      } else {
        return StatusKind::Fallback;
      }
    }
    if (!fast_free_ready && !PlanLeafFreeSpace(ro,
                                               LeafFreeSpaceRequest{
                                                   .header_offset = hdr,
                                                   .usable_size = usable_size,
                                                   .cell_offset = cell_offset,
                                                   .cell_size = cell_size,
                                                   .is_root = (depth == 0U),
                                                   .removing_cell = true,
                                                   .known_free_bytes = cached_free,
                                               },
                                               plan)) {
      return StatusKind::Fallback;
    }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    bool keep_leaf_bounds = false;
    PageFrame::IndexPivotHint& leaf_hint = peek->index_pivot_hint();
    if (!plan.empties_root && search.cell_index > 0U && search.cell_index + 1U < plan.cell_count) {
      if (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64) {
        const PivotHintIdentity hid{
            .key = PivotHintKey(hint_key, kPivotTagInt64Leaf, prepared_key.desc0),
            .cell_count = static_cast<std::uint32_t>(plan.cell_count)};
        keep_leaf_bounds = MatchesPivotHint(leaf_hint, kPivotStateInt64Leaf, hid);
      } else if (prepared_key.kind == PreparedIndexKey::Kind::TextBinary) {
        const PivotHintIdentity hid{
            .key = PivotHintKey(hint_key, kPivotTagTextLeaf, prepared_key.desc0),
            .cell_count = static_cast<std::uint32_t>(plan.cell_count)};
        keep_leaf_bounds = MatchesPivotHint(leaf_hint, kPivotStateTextLeaf, hid);
      }
    }
#else
    constexpr bool keep_leaf_bounds = false;
#endif
    const MutableByteView writable = core.pager_->TryBorrowUnpinnedWritableSlot(
        cur_slot, cur_page,
        keep_leaf_bounds ? Pager::UnpinnedWritableHintPolicy::PreserveHeaderAndPivot
                         : Pager::UnpinnedWritableHintPolicy::PreserveHeader);
    if (writable.empty()) {
      return StatusKind::Fallback;
    }
    std::byte* const dst = writable.data();
    if (plan.empties_root) {
      std::memset(dst + static_cast<std::ptrdiff_t>(hdr + 1U), 0, 4U);
      dst[hdr + 7U] = std::byte{0};
      StoreBe16Unchecked(dst + hdr + 5U,
                         static_cast<std::uint16_t>(usable_size == 65536U ? 0U : usable_size));
      UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, 0U, usable_size,
                                  0U, 0U, usable_size - (hdr + 8U));
    } else {
      ApplyLeafFreeSpace(writable, hdr, plan);
      const std::size_t new_count = plan.cell_count - 1U;
      if (search.cell_index < new_count) {
        std::memmove(dst + static_cast<std::ptrdiff_t>(ptr_off),
                     dst + static_cast<std::ptrdiff_t>(ptr_off + 2U),
                     2U * (new_count - search.cell_index));
      }
      StoreBe16Unchecked(dst + hdr + 3U, static_cast<std::uint16_t>(new_count));
      UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, new_count,
                                  plan.updated_content_offset, plan.updated_first_freeblock,
                                  plan.new_fragments, plan.new_free_bytes);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (keep_leaf_bounds) [[likely]] {
        leaf_hint.cell_count = static_cast<std::uint16_t>(new_count);
        if (leaf_hint.state == kPivotStateTextLeaf) {
          UpdateTextLeafSamplesOnDelete(leaf_hint, search.cell_index);
        }
        if (leaf_hint.state == kPivotStateInt64Leaf || leaf_hint.state == kPivotStateTextLeaf) {
          RecordLastIndexLeaf(core, root_page, root_entry, cur_page, leaf_hint, prepared_key.desc0);
        }
      } else if (root_entry != nullptr &&
                 (prepared_key.kind == PreparedIndexKey::Kind::TwoInt64 ||
                  prepared_key.kind == PreparedIndexKey::Kind::TextBinary)) {
        root_entry->last_index_leaf_valid = false;
      }
#endif
    }
    return StatusKind::Done;
  }

  template <bool IsInsert>
  [[nodiscard]] static StatusKind RunFastIndexLeafMutation(
      BtreeWriterCore& core, PageNumber root_page, const BtreePageGeometry& geom,
      const PreparedIndexKey& prepared_key, [[maybe_unused]] ByteView record,
      std::span<const SqlValue> values, std::span<const IndexColumnOrder> columns,
      [[maybe_unused]] std::optional<std::size_t> unique_key_count,
      const FastRootEntry* known_entry) noexcept {
    const std::size_t page_size = geom.page_size().value();
    const std::size_t usable_size = geom.usable_size().value();
    const std::size_t max_index_local = geom.maximum_index_local_payload().value();
    const PageCache* const fast_cache = core.pager_->TryFastWriteCacheForPeek();
    const std::uint32_t page_count = core.pager_->page_count();
    const std::uint32_t locking_page = geom.locking_page().value();
    PageNumber cur_page = root_page;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    const FastRootEntry* const root_entry =
        known_entry != nullptr ? known_entry : core.FindRootEntry(root_page);
    std::size_t start_depth = 0U;
    PageCache::BorrowableSlot matched_slot{};
    if (TryMatchLastIndexLeaf(core, root_page, geom, prepared_key, fast_cache, page_count,
                              root_entry, cur_page, &matched_slot)) {
      start_depth = 1U;
    }
#else
    (void)known_entry;
    const FastRootEntry* const root_entry = nullptr;
    constexpr std::size_t start_depth = 0U;
    const PageCache::BorrowableSlot matched_slot{};
#endif
    for (std::size_t depth = start_depth; depth < kMaximumBtreeDepth; ++depth) {
      const std::uint32_t pg = cur_page.value();
      if (pg == 0U || pg > page_count || pg == locking_page) {
        return StatusKind::Fallback;
      }
      const PageCache::BorrowableSlot cur_slot =
          (depth == start_depth && matched_slot.valid())
              ? matched_slot
              : (fast_cache != nullptr ? fast_cache->TryPeekBorrowableSlotFast(cur_page)
                                       : PageCache::BorrowableSlot{});
      const PageFrame* const peek =
          cur_slot.valid()
              ? cur_slot.frame()
              : (fast_cache != nullptr ? nullptr : core.pager_->TryPeekCachedFrame(cur_page));
      if (peek == nullptr) {
        return StatusKind::Fallback;
      }
      const ByteView ro = peek->bytes();
      const std::uint64_t hint_key = BtreePageView::HeaderHintKey(cur_page, geom);
      std::optional<std::size_t> cached_free;
      bool is_leaf = false;
      std::size_t cell_count = 0U;
      std::size_t content_offset = 0U;
      std::size_t first_fb = 0U;
      std::size_t fragments = 0U;
      std::size_t ptr_array_off = 0U;
      bool has_rightmost = false;
      PageNumber rightmost_child{};
      BtreePageSearchResult search{};
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      bool searched_raw = false;
      const PageFrame::HeaderHint& hh = peek->header_hint();
      if (hh.key == hint_key && peek->page_number() == cur_page && ro.size() == page_size)
          [[likely]] {
        const auto ptype = static_cast<BtreePageType>(static_cast<std::uint8_t>(hh.word0 & 0xFFU));
        if (ptype == BtreePageType::LeafIndex || ptype == BtreePageType::InteriorIndex) [[likely]] {
          is_leaf = (ptype == BtreePageType::LeafIndex);
          fragments = static_cast<std::size_t>((hh.word0 >> 8U) & 0xFFU);
          first_fb = static_cast<std::size_t>((hh.word0 >> 16U) & 0xFFFFU);
          cell_count = static_cast<std::size_t>((hh.word0 >> 32U) & 0xFFFFU);
          const auto raw_content = static_cast<std::size_t>((hh.word0 >> 48U) & 0xFFFFU);
          content_offset = raw_content == 0U ? 65536U : raw_content;
          ptr_array_off = static_cast<std::size_t>((hh.word1 >> 33U) & 0xFFFFU);
          has_rightmost = ((hh.word1 >> 32U) & 1U) != 0U;
          if (has_rightmost) {
            rightmost_child = PageNumber{static_cast<std::uint32_t>(hh.word1 & 0xFFFFFFFFU)};
          } else if ((hh.word1 & kLeafFreeBytesValidBit) != 0U) {
            cached_free = static_cast<std::size_t>(hh.word1 & kLeafFreeBytesMask);
          }
          if (cell_count == 0U) {
            if constexpr (!IsInsert) {
              if (depth == 0U && is_leaf) {
                return StatusKind::NotFound;
              }
            }
            if (!is_leaf || depth != 0U) {
              return StatusKind::Fallback;
            }
          }
          const RawIndexPageView raw_page{
              .page = ro,
              .cell_pointer_array_offset = ptr_array_off,
              .cell_count = cell_count,
              .cell_content_offset = content_offset,
              .usable_size = usable_size,
              .max_local = max_index_local,
              .locking_page = locking_page,
              .is_leaf = is_leaf,
          };
          searched_raw =
              TrySearchCachedIndexPageRaw(raw_page, prepared_key, *peek, hint_key, search);
        }
      }
#else
      (void)page_size;
      if constexpr (IsInsert) {
        (void)max_index_local;
      }
      constexpr bool searched_raw = false;
#endif
      if (!searched_raw) [[unlikely]] {
        FallbackSearchResult fb{};
        if (!TrySearchIndexPageFallback(core,
                                        FallbackSearchRequest{
                                            .peek = peek,
                                            .cur_page = cur_page,
                                            .geom = geom,
                                            .hint_key = hint_key,
                                            .depth = depth,
                                            .allow_empty_root_not_found = !IsInsert,
                                            .prepared_key = &prepared_key,
                                            .values = values,
                                            .columns = columns,
                                        },
                                        fb)) {
          return StatusKind::Fallback;
        }
        if constexpr (!IsInsert) {
          if (fb.empty_root_not_found) {
            return StatusKind::NotFound;
          }
        }
        search = fb.search;
        is_leaf = fb.is_leaf;
        cell_count = fb.cell_count;
        content_offset = fb.content_offset;
        first_fb = fb.first_fb;
        fragments = fb.fragments;
        ptr_array_off = fb.ptr_array_off;
        has_rightmost = fb.has_rightmost;
        rightmost_child = fb.rightmost_child;
        cached_free = fb.cached_free;
      }
      if (!is_leaf) {
        if (search.comparison == 0) {
          if constexpr (IsInsert) {
            if (unique_key_count.has_value() && *unique_key_count == values.size() &&
                !std::ranges::any_of(values, [](const SqlValue& v) noexcept {
                  return v.type() == SqlValueType::Null;
                })) {
              return StatusKind::Duplicate;
            }
          }
          return StatusKind::Fallback;
        }
        if (search.insertion_index == cell_count) {
          if (!has_rightmost) {
            return StatusKind::Fallback;
          }
          cur_page = rightmost_child;
          continue;
        }
        std::uint16_t raw_off = 0U;
        std::memcpy(&raw_off, ro.data() + ptr_array_off + (search.insertion_index * 2U),
                    sizeof(raw_off));
        const std::size_t cell_off =
            std::endian::native == std::endian::little ? std::byteswap(raw_off) : raw_off;
        if (cell_off < content_offset || cell_off > usable_size - 5U) [[unlikely]] {
          return StatusKind::Fallback;
        }
        std::uint32_t raw_child = 0U;
        std::memcpy(&raw_child, ro.data() + cell_off, sizeof(raw_child));
        const std::uint32_t child =
            std::endian::native == std::endian::little ? std::byteswap(raw_child) : raw_child;
        if (child == 0U || child > page_count || child == locking_page) [[unlikely]] {
          return StatusKind::Fallback;
        }
        cur_page = PageNumber{child};
        continue;
      }

      const std::size_t hdr = cur_page == PageNumber{1} ? 100U : 0U;
      const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
      const FastIndexLeafContext leaf_ctx{
          .core = core,
          .root_page = root_page,
          .geom = geom,
          .prepared_key = prepared_key,
          .record = record,
          .values = values,
          .columns = columns,
          .unique_key_count = unique_key_count,
          .root_entry = root_entry,
          .cur_page = cur_page,
          .cur_slot = cur_slot,
          .peek = peek,
          .ro = ro,
          .hint_key = hint_key,
          .depth = depth,
          .usable_size = usable_size,
          .max_index_local = max_index_local,
          .hdr = hdr,
          .pointer_end = pointer_end,
          .cell_count = cell_count,
          .content_offset = content_offset,
          .first_fb = first_fb,
          .fragments = fragments,
          .cached_free = cached_free,
          .search = search,
      };
      if constexpr (IsInsert) {
        return ApplyFastIndexLeafInsert(leaf_ctx);
      } else {
        return ApplyFastIndexLeafDelete(leaf_ctx);
      }
    }
    return StatusKind::Fallback;
  }
};

IndexBtreeWriter::FastMutationStatus BtreeWriterCore::TryEncodeAndFastInsertIndex(
    PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
    std::optional<std::size_t> unique_key_count, const FastRootEntry* known_entry,
    ByteView* encoded_out) noexcept {
  using StatusKind = IndexBtreeWriter::FastMutationStatus;
  const PreparedIndexKey prepared_key = PrepareIndexKey(values, info, record_options_, 0);
  const ByteView record =
      TryEncodePreparedIndexRecord(prepared_key, values, fast_index_record_buf_);
  if (encoded_out != nullptr) {
    *encoded_out = record;
  }
  if (record.empty() || !geometry_.has_value() || database_->HasCursorsFast(root_page) ||
      (info.fast_key_flags() & IndexComparisonInfo::kFastAllBuiltinCollations) == 0U) {
    return StatusKind::Fallback;
  }
  const BtreePageGeometry& geom = *geometry_;
  if (record.size() > geom.maximum_index_local_payload().value()) {
    return StatusKind::Fallback;
  }
  return IndexFastOps::RunFastIndexLeafMutation<true>(*this, root_page, geom, prepared_key, record,
                                                      values, info.columns(), unique_key_count,
                                                      known_entry);
}

IndexBtreeWriter::FastMutationStatus BtreeWriterCore::TryFastIndexLeafDeleteBorrowOnly(
    PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
    const FastRootEntry* known_entry) noexcept {
  using StatusKind = IndexBtreeWriter::FastMutationStatus;
  if (!geometry_.has_value() || database_->HasCursorsFast(root_page) ||
      (info.fast_key_flags() & IndexComparisonInfo::kFastAllBuiltinCollations) == 0U) {
    return StatusKind::Fallback;
  }
  const PreparedIndexKey prepared_key = PrepareIndexKey(values, info, record_options_, 0);
  return IndexFastOps::RunFastIndexLeafMutation<false>(*this, root_page, *geometry_, prepared_key,
                                                       ByteView{}, values, info.columns(),
                                                       std::nullopt, known_entry);
}

bool BtreeWriterCore::TryFastFindIndexPrefixRowId(
    PageNumber root_page, std::span<const SqlValue> key, const IndexComparisonInfo& info,
    std::optional<std::int64_t>& rowid_out) const noexcept {
  if (!geometry_.has_value()) {
    return false;
  }
  const BtreePageGeometry geom = *geometry_;
  const auto columns = info.columns();
  if (key.empty() || key.size() >= columns.size()) {
    return false;
  }
  const PreparedIndexKey prepared_key =
      PrepareIndexKey(key, info, record_options_, /*prefix_bias=*/1);
  PageNumber cur_page = root_page;
  std::optional<BtreePageView> best_interior_view;
  std::size_t best_interior_index = 0U;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const PageFrame* const peek = pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return false;
    }
    std::optional<BtreePageView> view;
    std::uint64_t hint_key = 0U;
    if (!TryParseCachedPage(*peek, cur_page, geom, view, nullptr, &hint_key)) {
      auto parsed = ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return false;
      }
      hint_key = BtreePageView::HeaderHintKey(cur_page, geom);
      view.emplace(*parsed);
    }
    if (!view.has_value()) {
      return false;
    }
    const BtreePageView& page_view = *view;
    if (page_view.is_table()) {
      return false;
    }
    const std::size_t cell_count = page_view.cell_count();
    if (cell_count == 0U) {
      if (depth == 0U && page_view.is_leaf()) {
        rowid_out.reset();
        return true;
      }
      return false;
    }
    BtreePageSearchResult search{};
    if (!IndexFastOps::TrySearchIndexPagePrepared(page_view, cur_page, geom, prepared_key, key,
                                                  columns, record_options_, search, peek,
                                                  hint_key)) {
      return false;
    }
    if (!page_view.is_leaf()) {
      if (search.insertion_index < cell_count) {
        best_interior_view = page_view;
        best_interior_index = search.insertion_index;
      }
      PageNumber next_page{};
      if (!page_view.TryReadInteriorChild(search.insertion_index, next_page)) {
        return false;
      }
      cur_page = next_page;
      continue;
    }
    const BtreePageView* candidate_view = nullptr;
    std::size_t candidate_index = 0U;
    if (search.insertion_index < cell_count) {
      candidate_view = &page_view;
      candidate_index = search.insertion_index;
    } else if (best_interior_view.has_value()) {
      candidate_view = &(*best_interior_view);
      candidate_index = best_interior_index;
    } else {
      rowid_out.reset();
      return true;
    }
    ByteView local_payload{};
    if (!candidate_view->TryDecodeIndexLocalCell(candidate_index, local_payload)) {
      return false;
    }
    auto cmp = CompareEncodedIndexRecord(local_payload, key, columns, EqualPrefixResult::Equivalent,
                                         record_options_);
    if (!cmp.has_value()) {
      return false;
    }
    if (cmp->ordering != std::weak_ordering::equivalent) {
      rowid_out.reset();
      return true;
    }
    auto record = RecordView::Parse(local_payload, record_options_);
    if (!record.has_value() || record->field_count() != columns.size()) {
      return false;
    }
    auto field = record->field(record->field_count() - 1U);
    if (!field.has_value()) {
      return false;
    }
    const std::optional<std::int64_t> rid = field->integer_value();
    if (!rid.has_value()) {
      return false;
    }
    rowid_out = rid;
    return true;
  }
  return false;
}

}  // namespace btree_internal

IndexFastMutationStatus BtreeWriteSession::TryInsertIndexFast(
    const FastWriteRootHandle& handle, std::span<const SqlValue> values,
    const IndexComparisonInfo& info, std::optional<std::size_t> unique_key_count) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size() ||
      (unique_key_count.has_value() && *unique_key_count > values.size()) ||
      !core_->TryValidateFastWriteRoot(handle, false)) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryEncodeAndFastInsertIndex(handle.root_page_, values, info, unique_key_count,
                                            handle.entry_);
}

IndexFastMutationStatus BtreeWriteSession::TryDeleteIndexFast(
    const FastWriteRootHandle& handle, std::span<const SqlValue> values,
    const IndexComparisonInfo& info) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size() ||
      !core_->TryValidateFastWriteRoot(handle, false)) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafDeleteBorrowOnly(handle.root_page_, values, info, handle.entry_);
}

IndexFastMutationStatus BtreeWriteSession::TryInsertIndexFast(
    PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
    std::optional<std::size_t> unique_key_count) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size() ||
      (unique_key_count.has_value() && *unique_key_count > values.size())) {
    return IndexFastMutationStatus::Fallback;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, false, incarnation)) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryEncodeAndFastInsertIndex(root_page, values, info, unique_key_count);
}

IndexFastMutationStatus BtreeWriteSession::TryDeleteIndexFast(
    PageNumber root_page, std::span<const SqlValue> values,
    const IndexComparisonInfo& info) noexcept {
  if (core_ == nullptr || values.size() != info.columns().size()) {
    return IndexFastMutationStatus::Fallback;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, false, incarnation)) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafDeleteBorrowOnly(root_page, values, info);
}

bool BtreeWriteSession::TryFindIndexPrefixRowIdFast(
    PageNumber root_page, std::span<const SqlValue> key, const IndexComparisonInfo& info,
    std::optional<std::int64_t>& rowid_out) noexcept {
  if (core_ == nullptr || key.empty() || key.size() >= info.columns().size()) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, false, incarnation) &&
         core_->TryFastFindIndexPrefixRowId(root_page, key, info, rowid_out);
}

}  // namespace modern_sqlite
