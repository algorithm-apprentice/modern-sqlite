#include "modern_sqlite/storage/btree/writer.hpp"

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
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "writer_core.hpp"
#include "writer_internal.hpp"
#include "writer_ptrmap.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] Error Misuse(std::string_view message) noexcept { return Error::Misuse(message); }

[[nodiscard]] Error Corruption(std::string_view message) noexcept {
  return Error::Corruption(message);
}

[[nodiscard]] Error NotFound(std::string_view message) noexcept { return Error::NotFound(message); }

[[nodiscard]] Error SchemaChanged(std::string_view message) noexcept {
  return Error::SchemaChanged(message);
}

[[nodiscard]] Error Protocol(std::string_view message) noexcept { return Error::Protocol(message); }

[[nodiscard]] Error TooLarge(std::string_view message) noexcept { return Error::TooLarge(message); }

[[nodiscard]] ByteView TryEncodeIndexRecordStack(std::span<const SqlValue> values, bool allow_const,
                                                 std::array<std::byte, 256>& buf) noexcept {
  const std::size_t n = values.size();
  if (n == 0U || n > 16U) {
    return {};
  }
  if (n == 2U && values[1].type() == SqlValueType::Integer) [[likely]] {
    const SqlValue& v0 = values[0];
    const SqlValueType t0 = v0.type();
    const std::int64_t i1 = values[1].integer_value().value_or(0);
    const RecordIntSpec s1 = SelectRecordIntSpec(i1, allow_const);
    if (t0 == SqlValueType::Integer) {
      const std::int64_t i0 = v0.integer_value().value_or(0);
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
      const auto tv = v0.text_value();
      if (!tv.has_value()) {
        return {};
      }
      const std::string_view sv = tv->bytes();
      const std::size_t len = sv.size();
      if (len <= 57U) [[likely]] {
        std::byte* const dst = buf.data();
        dst[0] = std::byte{3};
        dst[1] = static_cast<std::byte>(13U + (2U * len));
        dst[2] = static_cast<std::byte>(s1.serial_type);
        if (len != 0U) {
          std::memcpy(dst + 3U, sv.data(), len);
        }
        EncodeRecordSignedInt(dst + 3U + len, i1, s1.byte_len);
        return ByteView{dst, 3U + len + s1.byte_len};
      }
    }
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

[[nodiscard]] bool TrySearchIndexPageCached(const BtreePageView& view,
                                            std::span<const SqlValue> key,
                                            std::span<const IndexColumnOrder> columns,
                                            RecordCodecOptions record_options, int prefix_bias,
                                            BtreePageSearchResult& result_out,
                                            [[maybe_unused]] const PageFrame* frame = nullptr,
                                            [[maybe_unused]] std::uint64_t hint_key = 0U) noexcept {
  const auto n = static_cast<std::uint32_t>(view.cell_count());
  if (n == 0U) {
    result_out = BtreePageSearchResult{.cell_index = 0U, .insertion_index = 0U, .comparison = -1};
    return true;
  }
  const auto has_default_null_placement = [](const IndexColumnOrder& col) noexcept {
    return col.null_placement() == (col.direction() == IndexSortDirection::Descending
                                        ? IndexNullPlacement::Last
                                        : IndexNullPlacement::First);
  };
  const bool allow_const = record_options.schema_format >= DatabaseSchemaFormat::Four;
  if (key.size() == 1U && key[0].type() == SqlValueType::Integer &&
      has_default_null_placement(columns[0]) &&
      (columns[0].direction() == IndexSortDirection::Ascending ||
       columns[0].direction() == IndexSortDirection::Descending)) {
    const bool desc0 = columns[0].direction() == IndexSortDirection::Descending;
    const std::int64_t target0 = key[0].integer_value().value_or(0);
    const IndexInt64ProbeOptions probe_options{
        .target = target0,
        .prefix_bias = prefix_bias,
        .descending = desc0,
        .allow_const_ints = allow_const,
    };
    if (prefix_bias == 0) {
      if (view.TrySearchIndexInt64(probe_options, result_out)) {
        return true;
      }
    } else {
      std::uint32_t lo = 0U;
      std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (frame != nullptr && hint_key != 0U && !view.is_leaf() && n >= 16U) {
        PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
        const std::uint64_t pkey =
            hint_key ^ (desc0 ? 0x2000000000000001ULL : 0x2000000000000000ULL);
        if (hint.state != 2U || hint.key != pkey || hint.cell_count != n) {
          if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
            if (view.TryBuildIndexInt64Pivots(allow_const, desc0, hint.pivots)) {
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
          std::uint32_t k_lo = 1U;
          std::uint32_t k_hi = 1U;
          for (int step = 0; step < 4; ++step) {
            const std::int64_t p_lo = hint.pivots[k_lo - 1U];
            const std::int64_t p_hi = hint.pivots[k_hi - 1U];
            k_lo = (k_lo << 1U) +
                   static_cast<std::uint32_t>(desc0 ? (p_lo > target0) : (p_lo < target0));
            k_hi = (k_hi << 1U) +
                   static_cast<std::uint32_t>(desc0 ? (p_hi >= target0) : (p_hi <= target0));
          }
          const std::uint32_t j_lo = k_lo - 16U;
          const std::uint32_t j_hi = k_hi - 16U;
          lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
          hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
        }
      }
#endif
      if (view.TrySearchIndexInt64Range(probe_options, lo, hi, result_out)) {
        return true;
      }
    }
  } else if (key.size() == 2U && key[0].type() == SqlValueType::Integer &&
             key[1].type() == SqlValueType::Integer && has_default_null_placement(columns[0]) &&
             has_default_null_placement(columns[1]) &&
             (columns[0].direction() == IndexSortDirection::Ascending ||
              columns[0].direction() == IndexSortDirection::Descending) &&
             (columns[1].direction() == IndexSortDirection::Ascending ||
              columns[1].direction() == IndexSortDirection::Descending)) {
    const bool desc0 = columns[0].direction() == IndexSortDirection::Descending;
    const std::int64_t target0 = key[0].integer_value().value_or(0);
    std::uint32_t lo = 0U;
    std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (frame != nullptr && hint_key != 0U && !view.is_leaf() && n >= 16U) {
      PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
      const std::uint64_t pkey = hint_key ^ (desc0 ? 0x2000000000000001ULL : 0x2000000000000000ULL);
      if (hint.state != 2U || hint.key != pkey || hint.cell_count != n) {
        if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
          if (view.TryBuildIndexInt64Pivots(allow_const, desc0, hint.pivots)) {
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
        std::uint32_t k_lo = 1U;
        std::uint32_t k_hi = 1U;
        for (int step = 0; step < 4; ++step) {
          const std::int64_t p_lo = hint.pivots[k_lo - 1U];
          const std::int64_t p_hi = hint.pivots[k_hi - 1U];
          k_lo = (k_lo << 1U) +
                 static_cast<std::uint32_t>(desc0 ? (p_lo > target0) : (p_lo < target0));
          k_hi = (k_hi << 1U) +
                 static_cast<std::uint32_t>(desc0 ? (p_hi >= target0) : (p_hi <= target0));
        }
        const std::uint32_t j_lo = k_lo - 16U;
        const std::uint32_t j_hi = k_hi - 16U;
        lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
        hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
      }
    }
#endif
    if (view.TrySearchIndexTwoInt64Range(
            IndexTwoInt64ProbeOptions{
                .target0 = target0,
                .target1 = key[1].integer_value().value_or(0),
                .prefix_bias = prefix_bias,
                .descending0 = desc0,
                .descending1 = columns[1].direction() == IndexSortDirection::Descending,
                .allow_const_ints = allow_const,
            },
            lo, hi, result_out)) {
      return true;
    }
  } else if ((key.size() == 1U || (key.size() == 2U && key[1].type() == SqlValueType::Integer &&
                                   has_default_null_placement(columns[1]) &&
                                   (columns[1].direction() == IndexSortDirection::Ascending ||
                                    columns[1].direction() == IndexSortDirection::Descending))) &&
             key[0].type() == SqlValueType::Text && &columns[0].collation() == &BinaryCollation() &&
             has_default_null_placement(columns[0]) &&
             (columns[0].direction() == IndexSortDirection::Ascending ||
              columns[0].direction() == IndexSortDirection::Descending)) {
    const auto text_val = key[0].text_value();
    if (text_val.has_value()) {
      const bool desc0 = columns[0].direction() == IndexSortDirection::Descending;
      const std::string_view sv = text_val->bytes();
      std::uint32_t lo = 0U;
      std::uint32_t hi = n;
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
      if (frame != nullptr && hint_key != 0U && !view.is_leaf() && n >= 16U) {
        PageFrame::IndexPivotHint& hint = frame->index_pivot_hint();
        const std::uint64_t pkey =
            hint_key ^ (desc0 ? 0x4000000000000001ULL : 0x4000000000000000ULL);
        if (hint.state != 4U || hint.key != pkey || hint.cell_count != n) {
          if (hint.state != 3U || hint.key != pkey || hint.cell_count != n) {
            IndexTextPivotBuildResult built{};
            if (view.TryBuildIndexTextPivots(allow_const, desc0, built)) {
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
          const auto load_be8 = [](std::string_view s, std::size_t off) noexcept -> std::uint64_t {
            if (off >= s.size()) {
              return 0U;
            }
            const std::size_t rem = s.size() - off;
            std::uint64_t w = 0U;
            std::memcpy(&w, s.data() + off, rem >= 8U ? 8U : rem);
            if constexpr (std::endian::native == std::endian::little) {
              w = std::byteswap(w);
            }
            return w;
          };
          const bool pref_ok =
              hint.prefix_len == 0U ||
              (load_be8(sv, 0U) >> ((8U - hint.prefix_len) * 8U)) == hint.prefix_word;
          if (pref_ok) {
            const std::uint64_t tw = load_be8(sv, hint.prefix_len);
            std::uint32_t k_lo = 1U;
            std::uint32_t k_hi = 1U;
            for (int step = 0; step < 4; ++step) {
              const auto p_lo = std::bit_cast<std::uint64_t>(hint.pivots[k_lo - 1U]);
              const auto p_hi = std::bit_cast<std::uint64_t>(hint.pivots[k_hi - 1U]);
              k_lo = (k_lo << 1U) + static_cast<std::uint32_t>(desc0 ? (p_lo > tw) : (p_lo < tw));
              k_hi = (k_hi << 1U) + static_cast<std::uint32_t>(desc0 ? (p_hi >= tw) : (p_hi <= tw));
            }
            const std::uint32_t j_lo = k_lo - 16U;
            const std::uint32_t j_hi = k_hi - 16U;
            lo = j_lo == 0U ? 0U : (((j_lo * n) >> 4U) + 1U);
            hi = j_hi == 15U ? n : (((j_hi + 1U) * n) >> 4U);
          }
        }
      }
#endif
      if (view.TrySearchIndexTextBinaryRange(
              IndexTextProbeOptions{
                  .target = sv,
                  .prefix_bias = prefix_bias,
                  .descending = desc0,
                  .allow_const_ints = allow_const,
                  .has_second_int64 = key.size() == 2U,
                  .target1 = key.size() == 2U ? key[1].integer_value().value_or(0) : 0,
                  .descending1 =
                      key.size() == 2U && columns[1].direction() == IndexSortDirection::Descending,
              },
              lo, hi, result_out)) {
        return true;
      }
    }
  }

  const EqualPrefixResult eq_mode =
      prefix_bias == 0 ? EqualPrefixResult::Equivalent
                       : (prefix_bias > 0 ? EqualPrefixResult::Greater : EqualPrefixResult::Less);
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

[[nodiscard]] bool TryCountLocalRecordFields(ByteView payload, std::size_t& count_out) noexcept {
  if (payload.empty()) {
    return false;
  }
  const auto hdr_b0 = std::to_integer<std::uint8_t>(payload[0]);
  if (hdr_b0 >= 0x80U || hdr_b0 < 1U || hdr_b0 > payload.size()) {
    return false;
  }
  std::size_t pos = 1U;
  std::size_t count = 0U;
  while (pos < hdr_b0) {
    const auto b = std::to_integer<std::uint8_t>(payload[pos]);
    if (b < 0x80U) {
      ++pos;
    } else {
      auto decoded = DecodeSqliteVarint(payload.subspan(pos, hdr_b0 - pos));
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

}  // namespace

namespace btree_internal {

Status BtreeWriterCore::CheckTransaction() const {
  const Pager* const pager = LivePager();
  if (pager == nullptr || !pager->in_write_transaction() ||
      pager->write_transaction_generation() != generation_) {
    return std::unexpected(SchemaChanged("B-tree writer belongs to an obsolete write transaction"));
  }
  if (const auto failure = pager->write_failure_code(); failure.has_value()) {
    return std::unexpected(Error::Make(*failure, "B-tree writer requires transaction rollback"));
  }
  return {};
}

Status BtreeWriterCore::CheckActive() const {
  auto transaction = CheckTransaction();
  if (!transaction.has_value()) {
    return transaction;
  }
  if (!HasActiveStatement()) {
    return std::unexpected(SchemaChanged("B-tree writer statement scope has ended"));
  }
  return {};
}

bool BtreeWriterCore::TryBeginManagedStatementFast(std::uint64_t& epoch_out) noexcept {
  if (pager_lifetime_ != nullptr && pager_lifetime_->pager == pager_ &&
      pager_->in_write_transaction() && pager_->write_transaction_generation() == generation_ &&
      !pager_->write_failure_code().has_value() && managed_ && !primary_statement_active_ &&
      extra_statement_epochs_.empty() &&
      next_statement_epoch_ != std::numeric_limits<std::uint64_t>::max()) {
    ++next_statement_epoch_;
    primary_statement_epoch_ = next_statement_epoch_;
    primary_statement_active_ = true;
    epoch_out = primary_statement_epoch_;
    return true;
  }
  return false;
}

Result<std::uint64_t> BtreeWriterCore::BeginManagedStatement() {
  std::uint64_t fast_epoch = 0U;
  if (TryBeginManagedStatementFast(fast_epoch)) {
    return fast_epoch;
  }
  auto transaction = CheckTransaction();
  if (!transaction.has_value()) {
    return std::unexpected(std::move(transaction.error()));
  }
  if (!managed_) {
    return std::unexpected(Misuse("B-tree writer session is not transaction-managed"));
  }
  if (next_statement_epoch_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(TooLarge("B-tree writer statement generation is exhausted"));
  }
  const std::uint64_t assigned = next_statement_epoch_ + 1U;
  if (!primary_statement_active_) {
    next_statement_epoch_ = assigned;
    primary_statement_epoch_ = assigned;
    primary_statement_active_ = true;
    return assigned;
  }
  try {
    extra_statement_epochs_.push_back(assigned);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
  next_statement_epoch_ = assigned;
  return assigned;
}

void BtreeWriterCore::EndManagedStatement(std::uint64_t epoch) noexcept {
  if (!managed_) {
    return;
  }
  if (primary_statement_active_ && primary_statement_epoch_ == epoch) {
    if (!extra_statement_epochs_.empty()) {
      primary_statement_epoch_ = extra_statement_epochs_.back();
      extra_statement_epochs_.pop_back();
    } else {
      primary_statement_active_ = false;
    }
    return;
  }
  for (std::size_t i = 0U; i < extra_statement_epochs_.size(); ++i) {
    if (extra_statement_epochs_[i] == epoch) {
      extra_statement_epochs_[i] = extra_statement_epochs_.back();
      extra_statement_epochs_.pop_back();
      return;
    }
  }
}

Status BtreeWriterCore::OnSavepointRollback() {
  const Pager* const pager = LivePager();
  if (pager == nullptr || !pager->in_write_transaction()) {
    return std::unexpected(
        SchemaChanged("B-tree writer savepoint rollback lost write transaction"));
  }
  auto claimed = pager_->ClaimWriteCoordinator();
  if (!claimed.has_value()) {
    return claimed;
  }
  generation_ = pager_->write_transaction_generation();
  for (auto& [page, entry] : root_incarnations_) {
    entry.verified = false;
    entry.rightmost_leaf_valid = false;
  }
  if (const DatabaseHeader* const header = pager_->header(); header != nullptr) {
    auto next_geometry = BtreePageGeometry::Create(header->page_size(), header->usable_size());
    if (!next_geometry.has_value()) {
      return std::unexpected(std::move(next_geometry.error()));
    }
    auto schema = NormalizeSchemaFormat(header->schema_format());
    if (!schema.has_value()) {
      return std::unexpected(std::move(schema.error()));
    }
    geometry_ = *next_geometry;
    record_options_.schema_format = static_cast<RecordSchemaFormat>(*schema);
  } else {
    geometry_.reset();
  }
  return {};
}

Result<BtreePageGeometry> BtreeWriterCore::geometry() const {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!geometry_.has_value()) {
    return std::unexpected(Misuse("database must be initialized before B-tree mutation"));
  }
  return *geometry_;
}

Status BtreeWriterCore::InitializeDatabase(BtreeDatabaseOptions options) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (pager_->page_count() != 0U || pager_->header() != nullptr || geometry_.has_value()) {
    return std::unexpected(Misuse("database is already initialized"));
  }
  auto initialized = btree_internal::InitializeBtreeDatabasePageOne(*pager_, options);
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  pager_->current_header_ = initialized->header;
  geometry_ = initialized->geometry;
  record_options_ = initialized->record_options;
  return {};
}

void BtreeWriterCore::InvalidateAllRightmostHints() noexcept {
  for (auto& [page, entry] : root_incarnations_) {
    entry.rightmost_leaf_valid = false;
  }
}

Result<std::pair<PageNumber, std::uint64_t>> BtreeWriterCore::CreateRoot(bool table) {
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  if (pager_->header() != nullptr && pager_->header()->largest_root_page().value() != 0U) {
    InvalidateAllRightmostHints();
    if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  MutationPageOwner owner{*pager_, database_};
  auto root = CreateBtreeRoot(owner, *page_geometry, table);
  if (!root.has_value()) {
    return std::unexpected(std::move(root.error()));
  }
  auto incarnation = TrackRoot(*root, true, true, table);
  if (!incarnation.has_value()) {
    owner.MarkRollbackRequiredAfter(incarnation.error().code(), owner.operation_checkpoint());
    return std::unexpected(std::move(incarnation.error()));
  }
  return std::pair{*root, *incarnation};
}

bool BtreeWriterCore::TryOpenRootFast(PageNumber root_page, bool table,
                                      std::uint64_t& incarnation_out) const noexcept {
  if (!IsActiveFast() || !geometry_.has_value() || root_page.value() == 0U ||
      root_page.value() > pager_->page_count() || root_page == geometry_->locking_page()) {
    return false;
  }
  const RootEntry* const cached = FindRootEntry(root_page);
  if (cached == nullptr || !cached->verified || cached->is_table != table) {
    return false;
  }
  incarnation_out = cached->incarnation;
  return true;
}

Result<std::uint64_t> BtreeWriterCore::OpenRoot(PageNumber root_page, bool table) {
  if (IsActiveFast() && geometry_.has_value()) {
    if (root_page.value() != 0U && root_page.value() <= pager_->page_count() &&
        root_page != geometry_->locking_page()) {
      if (const RootEntry* const cached = FindRootEntry(root_page);
          cached != nullptr && cached->verified && cached->is_table == table) {
        return cached->incarnation;
      }
    }
  }
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  if (root_page.value() == 0U || root_page.value() > pager_->page_count() ||
      root_page == page_geometry->locking_page()) {
    return std::unexpected(Corruption("B-tree root page is invalid"));
  }
  if (const RootEntry* const cached = FindRootEntry(root_page);
      cached != nullptr && cached->verified) {
    if (cached->is_table != table) {
      return std::unexpected(Corruption("B-tree root has the wrong kind"));
    }
    return cached->incarnation;
  }
  auto free = RootOnFreelist(root_page, *page_geometry);
  if (!free.has_value()) {
    return std::unexpected(std::move(free.error()));
  }
  if (*free) {
    return std::unexpected(Corruption("B-tree root page is on the freelist"));
  }
  auto pin = pager_->ReadPage(root_page);
  if (!pin.has_value()) {
    return std::unexpected(std::move(pin.error()));
  }
  auto page = BtreePageView::Parse(pin->frame().bytes(), root_page, *page_geometry);
  if (!page.has_value()) {
    return std::unexpected(std::move(page.error()));
  }
  if (page->is_table() != table) {
    return std::unexpected(Corruption("B-tree root has the wrong kind"));
  }
  return TrackRoot(root_page, false, true, table);
}

Result<std::uint64_t> BtreeWriterCore::ClearRoot(PageNumber root_page, BtreePageGeometry geometry) {
  InvalidateRightmostHint(root_page);
  auto saved = database_->SaveCursors(root_page, nullptr);
  if (!saved.has_value()) {
    return std::unexpected(std::move(saved.error()));
  }
  MutationPageOwner owner{*pager_, database_};
  return ClearBtree(owner, geometry, root_page);
}

Result<std::optional<BtreeRelocatedRoot>> BtreeWriterCore::DropAnyRoot(
    PageNumber root_page, bool allow_relocate_largest) {
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  if (root_page.value() < 2U || root_page.value() > pager_->page_count() ||
      root_page == page_geometry->locking_page()) {
    return std::unexpected(Corruption("B-tree root page is invalid"));
  }
  auto free = RootOnFreelist(root_page, *page_geometry);
  if (!free.has_value()) {
    return std::unexpected(std::move(free.error()));
  }
  if (*free) {
    return std::unexpected(Corruption("B-tree root page is on the freelist"));
  }
  {
    auto pin = pager_->ReadPage(root_page);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto page = BtreePageView::Parse(pin->frame().bytes(), root_page, *page_geometry);
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
  }
  return DropRootCompact(root_page, *page_geometry, allow_relocate_largest);
}

Status BtreeWriterCore::DropRoot(PageNumber root_page, BtreePageGeometry geometry) {
  auto res = DropRootCompact(root_page, geometry, false);
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  return {};
}

Result<std::optional<BtreeRelocatedRoot>> BtreeWriterCore::DropRootCompact(
    PageNumber root_page, BtreePageGeometry geometry, bool allow_relocate_largest) {
  if (root_page.value() >= 2U && database_->HasCursors(root_page)) {
    return std::unexpected(Error::Make(ErrorCode::Busy, "B-tree root has open cursors"));
  }
  if (allow_relocate_largest && pager_->header() != nullptr &&
      pager_->header()->largest_root_page().value() != 0U) {
    InvalidateAllRightmostHints();
    if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  MutationPageOwner owner{*pager_, database_};
  auto dropped =
      btree_internal::DropBtreeAndCompactRoot(owner, geometry, root_page, allow_relocate_largest);
  if (!dropped.has_value()) {
    return std::unexpected(std::move(dropped.error()));
  }
  InvalidateRoot(root_page);
  if (dropped->has_value()) {
    InvalidateRoot((*dropped)->from);
    InvalidateRoot((*dropped)->to);
  }
  return *dropped;
}

Result<std::uint32_t> BtreeWriterCore::RunIncrementalVacuum(std::uint32_t max_pages) {
  auto tx = CheckTransaction();
  if (!tx.has_value()) {
    return std::unexpected(std::move(tx.error()));
  }
  const std::optional<BtreePageGeometry> geom = geometry_;
  if (!geom.has_value()) {
    return std::uint32_t{0U};
  }
  InvalidateAllRightmostHints();
  if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
    return std::unexpected(std::move(saved.error()));
  }
  return btree_internal::RunIncrementalVacuumPages(*pager_, database_, *geom, max_pages);
}

Status BtreeWriterCore::ValidateRoot(PageNumber root_page, RootValidation validation) const {
  auto active = CheckActive();
  if (!active.has_value()) {
    return active;
  }
  if (!IsEpochActive(validation.statement_epoch)) {
    return std::unexpected(SchemaChanged("B-tree writer handle belongs to an ended statement"));
  }
  const RootEntry* found = FindRootEntry(root_page);
  if (found == nullptr || found->incarnation != validation.incarnation) {
    return std::unexpected(SchemaChanged("B-tree root handle is stale"));
  }
  return {};
}

void BtreeWriterCore::InvalidateRoot(PageNumber root_page) noexcept {
  if (RootEntry* found = FindRootEntry(root_page); found != nullptr) {
    ++found->incarnation;
    found->verified = false;
    found->rightmost_leaf_valid = false;
  }
}

void BtreeWriterCore::InvalidateRightmostHint(PageNumber root_page) noexcept {
  if (RootEntry* found = FindRootEntry(root_page); found != nullptr) {
    found->rightmost_leaf_valid = false;
  }
}

void BtreeWriterCore::UpdateRightmostHint(RightmostHintUpdate update) noexcept {
  if (RootEntry* found = FindRootEntry(update.root_page); found != nullptr) {
    found->rightmost_leaf = update.leaf_page;
    found->rightmost_max_rowid = update.max_rowid;
    found->rightmost_write_generation = pager_->write_transaction_generation();
    found->rightmost_leaf_valid = true;
  }
}

Result<bool> BtreeWriterCore::TryBulkBuildInt64Index(
    PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!geometry_.has_value() || database_->HasCursors(root_page) ||
      record_options_.schema_format != RecordSchemaFormat::Four) {
    return false;
  }
  if (database_->HasCursors(PageNumber{1})) {
    auto saved = database_->SaveCursors(PageNumber{1}, nullptr);
    if (!saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  const DatabaseHeader* const hdr = pager_->header();
  if (hdr == nullptr || hdr->largest_root_page().value() != 0U) {
    return false;
  }
  auto built =
      btree_internal::TryBulkBuildSortedInt64Index(*pager_, root_page, *geometry_, sorted_pairs);
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return *built;
}

Result<bool> BtreeWriterCore::TryBulkBuildRealIndex(
    PageNumber root_page, std::span<const BulkIndexRealPair> sorted_pairs) {
  auto active = CheckActive();
  if (!active.has_value()) {
    return std::unexpected(std::move(active.error()));
  }
  if (!geometry_.has_value() || database_->HasCursors(root_page) ||
      record_options_.schema_format != RecordSchemaFormat::Four) {
    return false;
  }
  if (database_->HasCursors(PageNumber{1})) {
    auto saved = database_->SaveCursors(PageNumber{1}, nullptr);
    if (!saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  const DatabaseHeader* const hdr = pager_->header();
  if (hdr == nullptr || hdr->largest_root_page().value() != 0U) {
    return false;
  }
  auto built =
      btree_internal::TryBulkBuildSortedRealIndex(*pager_, root_page, *geometry_, sorted_pairs);
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return *built;
}

Result<WritableCursor> BtreeWriterCore::OpenTableCursor(MutationPageOwner& owner,
                                                        PageNumber root_page) const {
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  return WritableCursor::OpenTable(*database_, owner, root_page, *page_geometry);
}

Result<WritableCursor> BtreeWriterCore::OpenIndexCursor(MutationPageOwner& owner,
                                                        PageNumber root_page,
                                                        IndexComparisonInfo comparison_info) const {
  auto page_geometry = geometry();
  if (!page_geometry.has_value()) {
    return std::unexpected(std::move(page_geometry.error()));
  }
  return WritableCursor::OpenIndex(*database_, owner, root_page, std::move(comparison_info),
                                   record_options_, *page_geometry);
}

Result<std::uint64_t> BtreeWriterCore::TrackRoot(PageNumber root_page, bool recreate, bool verified,
                                                 bool is_table) {
  try {
    auto [entry, inserted] = root_incarnations_.try_emplace(
        root_page.value(),
        RootEntry{.incarnation = 0U, .verified = verified, .is_table = is_table});
    if (!inserted) {
      if (recreate) {
        ++entry->second.incarnation;
        entry->second.rightmost_leaf_valid = false;
      }
      entry->second.verified = verified;
      entry->second.is_table = is_table;
    }
    return entry->second.incarnation;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> BtreeWriterCore::RootOnFreelist(PageNumber root_page,
                                             BtreePageGeometry geometry) const {
  // In WAL concurrent write mode pages never spill clean to disk/WAL mid-transaction, so a
  // clean Page 1 guarantees pager_->header() still matches the snapshot freelist state.
  if (const DatabaseHeader* const hdr = pager_->header();
      hdr != nullptr && pager_->wal_concurrent_write() && !pager_->IsPageDirty(PageNumber{1}) &&
      hdr->freelist_page_count() == 0U && hdr->first_freelist_trunk().value() == 0U) {
    return false;
  }
  auto page_one = pager_->ReadPage(PageNumber{1});
  if (!page_one.has_value()) {
    return std::unexpected(std::move(page_one.error()));
  }
  const ByteView header = page_one->frame().bytes();
  const auto declared_count = LoadBigEndian<std::uint32_t>(header.subspan<36U, 4U>());
  PageNumber trunk{LoadBigEndian<std::uint32_t>(header.subspan<32U, 4U>())};
  if ((declared_count == 0U) != (trunk.value() == 0U)) {
    return std::unexpected(Corruption("freelist header count and trunk disagree"));
  }
  std::uint32_t remaining = declared_count;
  while (trunk.value() != 0U) {
    if (remaining == 0U || trunk.value() > pager_->page_count() ||
        trunk == geometry.locking_page()) {
      return std::unexpected(Corruption("freelist trunk chain is invalid"));
    }
    if (trunk == root_page) {
      return true;
    }
    auto pin = pager_->ReadPage(trunk);
    if (!pin.has_value()) {
      return std::unexpected(std::move(pin.error()));
    }
    auto view = FreelistTrunkView::Parse(pin->frame().bytes(), geometry);
    if (!view.has_value()) {
      return std::unexpected(std::move(view.error()));
    }
    if (view->leaf_count() > remaining - 1U) {
      return std::unexpected(Corruption("freelist contains more pages than declared"));
    }
    --remaining;
    for (std::size_t index = 0U; index < view->leaf_count(); ++index) {
      auto leaf = view->leaf_page(index);
      if (!leaf.has_value()) {
        return std::unexpected(std::move(leaf.error()));
      }
      if (*leaf == root_page) {
        return true;
      }
      --remaining;
    }
    trunk = view->next_trunk().value_or(PageNumber{});
  }
  if (remaining != 0U) {
    return std::unexpected(Corruption("freelist contains fewer pages than declared"));
  }
  return false;
}

Result<ReadPagePin> BtreeWriterCore::ReadPage1ForValidation(Pager& pager) {
  return pager.ReadPage1WithoutConcurrentSchemaMark();
}

IndexBtreeWriter::FastMutationStatus BtreeWriterCore::TryFastIndexLeafInsertBorrowOnly(
    PageNumber root_page, ByteView record, std::span<const SqlValue> values,
    const IndexComparisonInfo& info, std::optional<std::size_t> unique_key_count) noexcept {
  using StatusKind = IndexBtreeWriter::FastMutationStatus;
  if (!geometry_.has_value() || database_->HasCursors(root_page)) {
    return StatusKind::Fallback;
  }
  const BtreePageGeometry geom = *geometry_;
  if (record.size() > geom.maximum_index_local_payload().value()) {
    return StatusKind::Fallback;
  }
  std::array<std::byte, 9> payload_vbuf;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::size_t payload_vlen = 1U;
  if (record.size() < 0x80U) [[likely]] {
    payload_vbuf[0] = static_cast<std::byte>(record.size());
  } else {
    const auto payload_vlen_res = EncodeSqliteVarint(record.size(), MutableByteView{payload_vbuf});
    if (!payload_vlen_res.has_value()) {
      return StatusKind::Fallback;
    }
    payload_vlen = payload_vlen_res->value();
  }
  const std::size_t unpadded = payload_vlen + record.size();
  const std::size_t cell_size = unpadded < 4U ? 4U : unpadded;

  const auto columns = info.columns();
  const PageCache* const fast_cache = pager_->TryFastReadCacheForPeek();
  const std::uint32_t page_count = pager_->page_count();
  const std::uint32_t locking_page = geom.locking_page().value();
  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) {
      return StatusKind::Fallback;
    }
    const PageFrame* const peek = fast_cache != nullptr
                                      ? fast_cache->TryPeekCachedFrameFast(cur_page)
                                      : pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return StatusKind::Fallback;
    }
    std::optional<BtreePageView> view;
    std::optional<std::size_t> cached_free;
    std::uint64_t hint_key = 0U;
    if (!TryParseCachedPage(*peek, cur_page, geom, view, &cached_free, &hint_key)) {
      auto parsed = ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return StatusKind::Fallback;
      }
      hint_key = BtreePageView::HeaderHintKey(cur_page, geom);
      view.emplace(*parsed);
    }
    if (!view.has_value()) {
      return StatusKind::Fallback;
    }
    const BtreePageView& page_view = *view;
    if (page_view.is_table()) {
      return StatusKind::Fallback;
    }
    const std::size_t cell_count = page_view.cell_count();
    if (cell_count == 0U && (!page_view.is_leaf() || depth != 0U)) {
      return StatusKind::Fallback;
    }
    BtreePageSearchResult search{};
    if (!TrySearchIndexPageCached(page_view, values, columns, record_options_, 0, search, peek,
                                  hint_key)) {
      return StatusKind::Fallback;
    }
    if (!page_view.is_leaf()) {
      if (search.comparison == 0) {
        return StatusKind::Fallback;
      }
      PageNumber next_page{};
      if (!page_view.TryReadInteriorChild(search.insertion_index, next_page)) {
        return StatusKind::Fallback;
      }
      cur_page = next_page;
      continue;
    }
    if (search.comparison == 0) {
      return StatusKind::Fallback;
    }
    if (unique_key_count.has_value()) {
      const std::size_t kcount = *unique_key_count;
      const std::span<const SqlValue> key_prefix = values.first(kcount);
      const bool has_null = std::ranges::any_of(
          key_prefix, [](const SqlValue& v) noexcept { return v.type() == SqlValueType::Null; });
      if (!has_null) {
        const bool is_root = (depth == 0U);
        if (!is_root && (search.insertion_index == 0U || search.insertion_index == cell_count)) {
          return StatusKind::Fallback;
        }
        const auto check_neighbor = [&](std::size_t idx) noexcept -> StatusKind {
          ByteView neighbor_local{};
          if (!page_view.TryDecodeIndexLocalCell(idx, neighbor_local)) {
            return StatusKind::Fallback;
          }
          auto cmp = CompareEncodedIndexRecord(neighbor_local, key_prefix, columns,
                                               EqualPrefixResult::Equivalent, record_options_);
          if (!cmp.has_value()) {
            return StatusKind::Fallback;
          }
          return cmp->ordering == std::weak_ordering::equivalent ? StatusKind::Duplicate
                                                                 : StatusKind::Done;
        };
        if (search.insertion_index > 0U) {
          const StatusKind st = check_neighbor(search.insertion_index - 1U);
          if (st != StatusKind::Done) {
            return st;
          }
        }
        if (search.insertion_index < cell_count) {
          const StatusKind st = check_neighbor(search.insertion_index);
          if (st != StatusKind::Done) {
            return st;
          }
        }
      }
    }

    const ByteView ro = peek->bytes();
    const std::size_t hdr = cur_page == PageNumber{1} ? 100U : 0U;
    const std::size_t usable_size = geom.usable_size().value();
    const std::size_t pointer_end = hdr + 8U + (cell_count * 2U);
    const std::size_t first_fb = page_view.first_freeblock();
    const std::size_t content_offset = page_view.cell_content_offset().value();
    std::optional<std::size_t> updated_free =
        (cached_free.has_value() && *cached_free >= cell_size + 2U)
            ? std::optional<std::size_t>{*cached_free - (cell_size + 2U)}
            : std::nullopt;
    std::size_t new_offset = 0U;
    std::size_t updated_content_offset = 0U;
    std::size_t updated_first_fb = first_fb;
    std::size_t updated_fragments = page_view.fragmented_free_bytes().value();
    bool direct_unallocated = false;
    LeafAllocPlan alloc{};
    if (first_fb == 0U && content_offset >= pointer_end &&
        cell_size + 2U <= content_offset - pointer_end) [[likely]] {
      direct_unallocated = true;
      new_offset = content_offset - cell_size;
      updated_content_offset = new_offset;
      updated_free = (content_offset - pointer_end) + updated_fragments - (cell_size + 2U);
    } else {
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

    const MutableByteView writable =
        pager_->TryBorrowUnpinnedWritableBytes(cur_page, /*preserve_header_hint=*/true);
    if (writable.empty()) {
      return StatusKind::Fallback;
    }
    if (direct_unallocated) [[likely]] {
      StoreBigEndian<std::uint16_t>(
          writable.subspan(hdr + 5U, 2U).first<2U>(),
          static_cast<std::uint16_t>(new_offset == 65536U ? 0U : new_offset));
    } else {
      ApplyLeafAllocateSpace(writable, hdr, alloc);
    }
    std::byte* const dst = writable.data();
    if (payload_vlen == 1U) [[likely]] {
      dst[new_offset] = payload_vbuf[0];
    } else {
      std::memcpy(dst + new_offset, payload_vbuf.data(), payload_vlen);
    }
    if (!record.empty()) {
      std::memcpy(dst + new_offset + payload_vlen, record.data(), record.size());
    }
    if (unpadded < cell_size) {
      std::memset(dst + new_offset + unpadded, 0, cell_size - unpadded);
    }
    const std::size_t ptr_off = hdr + 8U + (search.insertion_index * 2U);
    if (search.insertion_index < cell_count) {
      std::memmove(dst + static_cast<std::ptrdiff_t>(ptr_off + 2U),
                   dst + static_cast<std::ptrdiff_t>(ptr_off),
                   2U * (cell_count - search.insertion_index));
    }
    StoreBigEndian<std::uint16_t>(writable.subspan(ptr_off, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(new_offset));
    StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                  static_cast<std::uint16_t>(cell_count + 1U));
    UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, cell_count + 1U,
                                updated_content_offset, updated_first_fb, updated_fragments,
                                updated_free);
    return StatusKind::Done;
  }
  return StatusKind::Fallback;
}

IndexBtreeWriter::FastMutationStatus BtreeWriterCore::TryFastIndexLeafDeleteBorrowOnly(
    PageNumber root_page, std::span<const SqlValue> values,
    const IndexComparisonInfo& info) noexcept {
  using StatusKind = IndexBtreeWriter::FastMutationStatus;
  if (!geometry_.has_value() || database_->HasCursors(root_page)) {
    return StatusKind::Fallback;
  }
  const BtreePageGeometry geom = *geometry_;
  const auto columns = info.columns();
  const PageCache* const fast_cache = pager_->TryFastReadCacheForPeek();
  const std::uint32_t page_count = pager_->page_count();
  const std::uint32_t locking_page = geom.locking_page().value();
  PageNumber cur_page = root_page;
  for (std::size_t depth = 0U; depth < kMaximumBtreeDepth; ++depth) {
    const std::uint32_t pg = cur_page.value();
    if (pg == 0U || pg > page_count || pg == locking_page) {
      return StatusKind::Fallback;
    }
    const PageFrame* const peek = fast_cache != nullptr
                                      ? fast_cache->TryPeekCachedFrameFast(cur_page)
                                      : pager_->TryPeekCachedFrame(cur_page);
    if (peek == nullptr) {
      return StatusKind::Fallback;
    }
    std::optional<BtreePageView> view;
    std::optional<std::size_t> cached_free;
    std::uint64_t hint_key = 0U;
    if (!TryParseCachedPage(*peek, cur_page, geom, view, &cached_free, &hint_key)) {
      auto parsed = ParseCachedPage(*peek, cur_page, geom);
      if (!parsed.has_value()) {
        return StatusKind::Fallback;
      }
      hint_key = BtreePageView::HeaderHintKey(cur_page, geom);
      view.emplace(*parsed);
    }
    if (!view.has_value()) {
      return StatusKind::Fallback;
    }
    const BtreePageView& page_view = *view;
    if (page_view.is_table()) {
      return StatusKind::Fallback;
    }
    if (page_view.cell_count() == 0U) {
      if (depth == 0U && page_view.is_leaf()) {
        return StatusKind::NotFound;
      }
      return StatusKind::Fallback;
    }
    BtreePageSearchResult search{};
    if (!TrySearchIndexPageCached(page_view, values, columns, record_options_, 0, search, peek,
                                  hint_key)) {
      return StatusKind::Fallback;
    }
    if (!page_view.is_leaf()) {
      if (search.comparison == 0) {
        return StatusKind::Fallback;
      }
      PageNumber next_page{};
      if (!page_view.TryReadInteriorChild(search.insertion_index, next_page)) {
        return StatusKind::Fallback;
      }
      cur_page = next_page;
      continue;
    }
    if (search.comparison != 0) {
      return StatusKind::NotFound;
    }
    const ByteView ro = peek->bytes();
    const std::size_t hdr = cur_page == PageNumber{1} ? 100U : 0U;
    const std::size_t usable_size = geom.usable_size().value();
    const std::size_t ptr_off = hdr + 8U + (search.cell_index * 2U);
    if (ptr_off + 2U > ro.size()) {
      return StatusKind::Fallback;
    }
    const std::size_t cell_offset =
        LoadBigEndian<std::uint16_t>(ro.subspan(ptr_off, 2U).first<2U>());
    std::size_t cell_size = 0U;
    bool fast_cell_ok = false;
    if (values.size() == 2U && cell_offset >= page_view.cell_content_offset().value() &&
        cell_offset + 4U <= usable_size) [[likely]] {
      const std::byte* const cp = ro.data() + cell_offset;
      const auto ps = std::to_integer<std::uint8_t>(cp[0]);
      if (ps < 0x80U && ps >= 3U && ps <= geom.maximum_index_local_payload().value() &&
          cell_offset + 1U + ps <= usable_size && std::to_integer<std::uint8_t>(cp[1]) == 3U &&
          std::to_integer<std::uint8_t>(cp[2]) < 0x80U &&
          std::to_integer<std::uint8_t>(cp[3]) < 0x80U) [[likely]] {
        cell_size = std::max<std::size_t>(4U, 1U + static_cast<std::size_t>(ps));
        fast_cell_ok = true;
      }
    }
    if (!fast_cell_ok) {
      ByteView local_payload{};
      if (!page_view.TryDecodeLeafLocalCell(search.cell_index, local_payload)) {
        return StatusKind::Fallback;
      }
      std::size_t field_count = 0U;
      if (!TryCountLocalRecordFields(local_payload, field_count) || field_count != values.size()) {
        return StatusKind::Fallback;
      }
      const std::size_t cell_end =
          static_cast<std::size_t>(local_payload.data() - ro.data()) + local_payload.size();
      if (cell_end < cell_offset || cell_end > usable_size) {
        return StatusKind::Fallback;
      }
      cell_size = std::max<std::size_t>(4U, cell_end - cell_offset);
    }
    LeafFreeSpacePlan plan{};
    if (!PlanLeafFreeSpace(ro,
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
    const MutableByteView writable =
        pager_->TryBorrowUnpinnedWritableBytes(cur_page, /*preserve_header_hint=*/true);
    if (writable.empty()) {
      return StatusKind::Fallback;
    }
    if (plan.empties_root) {
      std::memset(writable.data() + static_cast<std::ptrdiff_t>(hdr + 1U), 0, 4U);
      writable[hdr + 7U] = std::byte{0};
      StoreBigEndian<std::uint16_t>(
          writable.subspan(hdr + 5U, 2U).first<2U>(),
          static_cast<std::uint16_t>(usable_size == 65536U ? 0U : usable_size));
      UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, 0U, usable_size,
                                  0U, 0U, usable_size - (hdr + 8U));
    } else {
      ApplyLeafFreeSpace(writable, hdr, plan);
      const std::size_t new_count = plan.cell_count - 1U;
      if (search.cell_index < new_count) {
        std::memmove(writable.data() + static_cast<std::ptrdiff_t>(ptr_off),
                     writable.data() + static_cast<std::ptrdiff_t>(ptr_off + 2U),
                     2U * (new_count - search.cell_index));
      }
      StoreBigEndian<std::uint16_t>(writable.subspan(hdr + 3U, 2U).first<2U>(),
                                    static_cast<std::uint16_t>(new_count));
      UpdateLeafHeaderHintWithKey(*peek, hint_key, BtreePageType::LeafIndex, hdr, new_count,
                                  plan.updated_content_offset, plan.updated_first_freeblock,
                                  plan.new_fragments, plan.new_free_bytes);
    }
    return StatusKind::Done;
  }
  return StatusKind::Fallback;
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
    if (!TrySearchIndexPageCached(page_view, key, columns, record_options_, /*prefix_bias=*/1,
                                  search, peek, hint_key)) {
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

namespace {

[[nodiscard]] Result<std::shared_ptr<btree_internal::BtreeWriterCore>> OpenWriterCore(
    BtreeDatabase& database, bool managed, MutableByteView page_scratch) {
  Pager& pager = database.pager();
  if (!pager.in_write_transaction() || pager.state() == PagerState::WriterFinished) {
    return std::unexpected(Misuse("B-tree write session requires an active write transaction"));
  }
  if (const auto failure = pager.write_failure_code(); failure.has_value()) {
    return std::unexpected(
        Error::Make(*failure, "B-tree write session requires transaction rollback"));
  }
  std::optional<BtreePageGeometry> geometry;
  RecordCodecOptions record_options;
  if (const DatabaseHeader* header = pager.header(); header != nullptr) {
    auto parsed = BtreePageGeometry::Create(header->page_size(), header->usable_size());
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    geometry = *parsed;
    auto schema = NormalizeSchemaFormat(header->schema_format());
    if (!schema.has_value()) {
      return std::unexpected(std::move(schema.error()));
    }
    record_options.schema_format = static_cast<RecordSchemaFormat>(*schema);
    auto encoding = NormalizeTextEncoding(header->text_encoding());
    if (!encoding.has_value()) {
      return std::unexpected(std::move(encoding.error()));
    }
    if (*encoding != DatabaseTextEncoding::Utf8) {
      return std::unexpected(
          Protocol("writable B-tree session does not support this database format"));
    }
    if (auto valid_hdr = btree_internal::ValidateWritableDatabaseHeader(pager, *header, *geometry);
        !valid_hdr.has_value()) {
      return std::unexpected(std::move(valid_hdr.error()));
    }
    auto page_one = btree_internal::BtreeWriterCore::ReadPage1ForValidation(pager);
    if (!page_one.has_value()) {
      return std::unexpected(std::move(page_one.error()));
    }
    auto root = BtreePageView::Parse(page_one->frame().bytes(), PageNumber{1}, *geometry);
    if (!root.has_value()) {
      return std::unexpected(std::move(root.error()));
    }
    if (!root->is_table()) {
      return std::unexpected(Corruption("page one is not a table B-tree root"));
    }
  } else if (pager.page_count() != 0U) {
    return std::unexpected(Corruption("nonempty writable pager has no database header"));
  }
  assert(page_scratch.size() == pager.page_size().value() + 8U);
  auto workspace = btree_internal::BtreeWriteWorkspace::Create(
      pager.page_size(), page_scratch.first(pager.page_size().value()));
  if (!workspace.has_value()) {
    return std::unexpected(std::move(workspace.error()));
  }
  std::shared_ptr<btree_internal::BtreeWriterCore> core;
  try {
    core = std::make_shared<btree_internal::BtreeWriterCore>(
        database, pager.write_transaction_generation(), std::move(*workspace), geometry,
        record_options, managed);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
  auto claimed = pager.ClaimWriteCoordinator();
  if (!claimed.has_value()) {
    return std::unexpected(std::move(claimed.error()));
  }
  return core;
}

}  // namespace

Result<BtreeWriteSession> BtreeWriteSession::Open(BtreeDatabase& database) {
  auto core = OpenWriterCore(database, false, database.pager().page_scratch_bytes());
  if (!core.has_value()) {
    return std::unexpected(std::move(core.error()));
  }
  return BtreeWriteSession{std::move(*core)};
}

Result<BtreeWriteSession> BtreeWriteSession::OpenManaged(BtreeDatabase& database) {
  auto core = OpenWriterCore(database, true, database.pager().page_scratch_bytes());
  if (!core.has_value()) {
    return std::unexpected(std::move(core.error()));
  }
  return BtreeWriteSession{std::move(*core)};
}

Result<std::uint64_t> BtreeWriteSession::BeginManagedStatement() {
  return core_ != nullptr
             ? core_->BeginManagedStatement()
             : Result<std::uint64_t>{std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::TryBeginManagedStatementFast(std::uint64_t& epoch_out) noexcept {
  return core_ != nullptr && core_->TryBeginManagedStatementFast(epoch_out);
}

void BtreeWriteSession::EndManagedStatement(std::uint64_t epoch) noexcept {
  if (core_ != nullptr) {
    core_->EndManagedStatement(epoch);
  }
}

Status BtreeWriteSession::OnSavepointRollback() {
  return core_ != nullptr ? core_->OnSavepointRollback()
                          : Status{std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

Status BtreeWriteSession::InitializeDatabase(BtreeDatabaseOptions options) {
  return core_ != nullptr ? core_->InitializeDatabase(options)
                          : Status{std::unexpected(Misuse("B-tree write session is moved from"))};
}

Result<TableBtreeWriter> BtreeWriteSession::CreateTableBtreeForEpoch(
    std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  auto created = core_->CreateRoot(true);
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  return TableBtreeWriter{core_, created->first, created->second, statement_epoch};
}

Result<TableBtreeWriter> BtreeWriteSession::CreateTableBtree() {
  return core_ != nullptr ? CreateTableBtreeForEpoch(core_->statement_epoch())
                          : Result<TableBtreeWriter>{
                                std::unexpected(Misuse("B-tree write session is moved from"))};
}

Result<IndexBtreeWriter> BtreeWriteSession::CreateIndexBtreeForEpoch(
    IndexComparisonInfo comparison_info, std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index B-tree requires comparison metadata"));
  }
  auto created = core_->CreateRoot(false);
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  return IndexBtreeWriter{core_, created->first, created->second, statement_epoch,
                          std::move(comparison_info)};
}

Result<IndexBtreeWriter> BtreeWriteSession::CreateIndexBtree(IndexComparisonInfo comparison_info) {
  return core_ != nullptr
             ? CreateIndexBtreeForEpoch(std::move(comparison_info), core_->statement_epoch())
             : Result<IndexBtreeWriter>{
                   std::unexpected(Misuse("B-tree write session is moved from"))};
}

Result<TableBtreeWriter> BtreeWriteSession::OpenTableBtreeForEpoch(PageNumber root_page,
                                                                   std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  auto incarnation = core_->OpenRoot(root_page, true);
  if (!incarnation.has_value()) {
    return std::unexpected(std::move(incarnation.error()));
  }
  return TableBtreeWriter{core_, root_page, *incarnation, statement_epoch};
}

Result<TableBtreeWriter> BtreeWriteSession::OpenTableBtree(PageNumber root_page) {
  return core_ != nullptr ? OpenTableBtreeForEpoch(root_page, core_->statement_epoch())
                          : Result<TableBtreeWriter>{
                                std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::TryOpenTableBtreeFastForEpoch(
    PageNumber root_page, std::uint64_t statement_epoch,
    std::optional<TableBtreeWriter>& out) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, true, incarnation)) {
    return false;
  }
  out.emplace(TableBtreeWriter{core_, root_page, incarnation, statement_epoch});
  return true;
}

bool BtreeWriteSession::TryOpenTableBtreeFast(PageNumber root_page,
                                              std::optional<TableBtreeWriter>& out) noexcept {
  return core_ != nullptr &&
         TryOpenTableBtreeFastForEpoch(root_page, core_->statement_epoch(), out);
}

bool BtreeWriteSession::TryInsertTableRightmostFast(PageNumber root_page, std::int64_t rowid,
                                                    ByteView payload) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryFastRightmostTableInsertBorrowOnly(root_page, rowid, payload);
}

bool BtreeWriteSession::TryValidateTableWriteRootFast(PageNumber root_page) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         !core_->HasCursorsOnRoot(root_page);
}

bool BtreeWriteSession::TryOpenWriteRootFast(PageNumber root_page, bool is_table) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, is_table, incarnation);
}

bool BtreeWriteSession::TryContainsTableRowIdFast(PageNumber root_page, std::int64_t rowid,
                                                  bool& found_out,
                                                  TableLeafHint* hint_out) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryContainsTableRowIdFast(root_page, rowid, found_out, hint_out);
}

bool BtreeWriteSession::TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                            std::optional<TableLeafHint> hint, bool& found_out,
                                            ByteView& local_payload_out,
                                            TableLeafHint* hint_out) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryPeekTableRowFast(root_page, rowid, hint, found_out, local_payload_out, hint_out);
}

bool BtreeWriteSession::TryUpdateTableInPlaceFast(PageNumber root_page, std::int64_t rowid,
                                                  ByteView payload,
                                                  std::optional<TableLeafHint> hint) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryFastTableReplaceInPlaceBorrowOnly(root_page, rowid, payload, hint);
}

bool BtreeWriteSession::TryDeleteTableFast(PageNumber root_page, std::int64_t rowid,
                                           bool& deleted_out,
                                           std::optional<TableLeafHint> hint) noexcept {
  if (core_ == nullptr) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  return core_->TryOpenRootFast(root_page, true, incarnation) &&
         core_->TryFastTableLeafDeleteBorrowOnly(root_page, rowid, deleted_out, hint);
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
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  const ByteView rec_view =
      TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
  if (rec_view.empty()) {
    return IndexFastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafInsertBorrowOnly(root_page, rec_view, values, info,
                                                 unique_key_count);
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

Result<bool> BtreeWriteSession::TryBulkBuildInt64Index(
    PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->TryBulkBuildInt64Index(root_page, sorted_pairs);
}

Result<bool> BtreeWriteSession::TryBulkBuildRealIndex(
    PageNumber root_page, std::span<const BulkIndexRealPair> sorted_pairs) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->TryBulkBuildRealIndex(root_page, sorted_pairs);
}

Result<IndexBtreeWriter> BtreeWriteSession::OpenIndexBtreeForEpoch(
    PageNumber root_page, IndexComparisonInfo comparison_info, std::uint64_t statement_epoch) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  if (comparison_info.columns().empty()) {
    return std::unexpected(Misuse("index B-tree requires comparison metadata"));
  }
  auto incarnation = core_->OpenRoot(root_page, false);
  if (!incarnation.has_value()) {
    return std::unexpected(std::move(incarnation.error()));
  }
  return IndexBtreeWriter{core_, root_page, *incarnation, statement_epoch,
                          std::move(comparison_info)};
}

Result<IndexBtreeWriter> BtreeWriteSession::OpenIndexBtree(PageNumber root_page,
                                                           IndexComparisonInfo comparison_info) {
  return core_ != nullptr ? OpenIndexBtreeForEpoch(root_page, std::move(comparison_info),
                                                   core_->statement_epoch())
                          : Result<IndexBtreeWriter>{
                                std::unexpected(Misuse("B-tree write session is moved from"))};
}

bool BtreeWriteSession::TryOpenIndexBtreeFastForEpoch(
    PageNumber root_page, const IndexComparisonInfo& comparison_info, std::uint64_t statement_epoch,
    std::optional<IndexBtreeWriter>& out) noexcept {
  if (core_ == nullptr || comparison_info.columns().empty()) {
    return false;
  }
  std::uint64_t incarnation = 0U;
  if (!core_->TryOpenRootFast(root_page, false, incarnation)) {
    return false;
  }
  out.emplace(IndexBtreeWriter{core_, root_page, incarnation, statement_epoch, comparison_info});
  return true;
}

bool BtreeWriteSession::TryOpenIndexBtreeFast(PageNumber root_page,
                                              const IndexComparisonInfo& comparison_info,
                                              std::optional<IndexBtreeWriter>& out) noexcept {
  return core_ != nullptr &&
         TryOpenIndexBtreeFastForEpoch(root_page, comparison_info, core_->statement_epoch(), out);
}

Status BtreeWriteSession::DropBtree(PageNumber root_page) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  auto res = core_->DropAnyRoot(root_page, false);
  return res.has_value() ? Status{} : Status{std::unexpected(std::move(res.error()))};
}

Result<std::optional<BtreeRelocatedRoot>> BtreeWriteSession::DropBtreeAndCompactRoot(
    PageNumber root_page) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->DropAnyRoot(root_page, true);
}

Result<std::uint32_t> BtreeWriteSession::RunIncrementalVacuum(std::uint32_t max_pages) {
  if (core_ == nullptr) {
    return std::unexpected(Misuse("B-tree write session is moved from"));
  }
  return core_->RunIncrementalVacuum(max_pages);
}

Result<std::uint32_t> BtreeWriteSession::RunAutoVacuumOnCommit(BtreeDatabase& database) {
  return btree_internal::RunAutoVacuumOnCommitImpl(database);
}

using btree_internal::ValidateIndexWriterHandle;

bool IndexBtreeWriter::requires_rollback() const noexcept {
  return core_ != nullptr && core_->requires_rollback();
}

bool IndexBtreeWriter::TryFindPrefixRowIdFast(
    std::span<const SqlValue> key, std::optional<std::int64_t>& rowid_out) const noexcept {
  if (core_ == nullptr || key.empty() || key.size() >= comparison_info_.columns().size() ||
      !core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    return false;
  }
  return core_->TryFastFindIndexPrefixRowId(root_page_, key, comparison_info_, rowid_out);
}

Result<std::optional<std::int64_t>> IndexBtreeWriter::FindPrefixRowId(
    std::span<const SqlValue> key) {
  std::optional<std::int64_t> fast_rowid;
  if (TryFindPrefixRowIdFast(key, fast_rowid)) {
    return fast_rowid;
  }
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (key.empty() || key.size() >= comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index prefix does not match comparison metadata"));
  }
  auto cursor = IndexBtreeCursor::Open(core_->database(), root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto found = cursor->Seek(key, BtreeSeekMode::GreaterOrEqual);
  if (!found.has_value()) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return std::optional<std::int64_t>{};
  }
  auto comparison = cursor->CompareCurrent(key);
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  if (*comparison != std::weak_ordering::equivalent) {
    return std::optional<std::int64_t>{};
  }
  auto payload = cursor->CopyPayload();
  if (!payload.has_value()) {
    return std::unexpected(std::move(payload.error()));
  }
  auto record = RecordView::Parse(payload->view(), core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  if (record->field_count() != comparison_info_.columns().size()) {
    return std::unexpected(Corruption("index record field count does not match metadata"));
  }
  auto field = record->field(record->field_count() - 1U);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  const std::optional<std::int64_t> rowid = field->integer_value();
  if (!rowid.has_value()) {
    return std::unexpected(Corruption("index record rowid suffix is not an integer"));
  }
  return rowid;
}

IndexBtreeWriter::FastMutationStatus IndexBtreeWriter::TryInsertFast(
    std::span<const SqlValue> values, std::optional<std::size_t> unique_key_count) noexcept {
  if (core_ == nullptr || values.size() != comparison_info_.columns().size() ||
      (unique_key_count.has_value() && *unique_key_count > values.size()) ||
      !core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    return FastMutationStatus::Fallback;
  }
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  const ByteView rec_view =
      TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
  if (rec_view.empty()) {
    return FastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafInsertBorrowOnly(root_page_, rec_view, values, comparison_info_,
                                                 unique_key_count);
}

Status IndexBtreeWriter::Insert(std::span<const SqlValue> values) {
  if (core_ != nullptr && values.size() == comparison_info_.columns().size() &&
      core_->ValidateRootFast(root_page_,
                              {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
    const ByteView rec_view =
        TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
    if (!rec_view.empty()) {
      if (core_->TryFastIndexLeafInsertBorrowOnly(root_page_, rec_view, values, comparison_info_,
                                                  std::nullopt) == FastMutationStatus::Done) {
        return {};
      }
      btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
      auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      std::vector<std::byte> scratch;
      return cursor->InsertIndex(rec_view, values, btree_internal::BtreeInsertMode::InsertOnly,
                                 scratch, core_->workspace(), true);
    }
  }
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  auto record = EncodeRecord(values, core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  return cursor->InsertIndex(record->view(), values, btree_internal::BtreeInsertMode::InsertOnly,
                             scratch, core_->workspace(), true);
}

Status IndexBtreeWriter::InsertSlow(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  const bool allow_const = core_->record_options().schema_format >= DatabaseSchemaFormat::Four;
  if (const ByteView rec_view =
          TryEncodeIndexRecordStack(values, allow_const, core_->fast_index_record_buf());
      !rec_view.empty()) {
    btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
    auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    std::vector<std::byte> scratch;
    return cursor->InsertIndex(rec_view, values, btree_internal::BtreeInsertMode::InsertOnly,
                               scratch, core_->workspace(), true);
  }
  auto record = EncodeRecord(values, core_->record_options());
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  return cursor->InsertIndex(record->view(), values, btree_internal::BtreeInsertMode::InsertOnly,
                             scratch, core_->workspace(), true);
}

Status IndexBtreeWriter::InsertEncoded(ByteView record) {
  auto inserted = InsertEncodedRecord(record, btree_internal::BtreeInsertMode::InsertOnly);
  return inserted.has_value() ? Status{} : Status{std::unexpected(std::move(inserted.error()))};
}

Result<bool> IndexBtreeWriter::InsertOrReplaceEncoded(ByteView record) {
  return InsertEncodedRecord(record, btree_internal::BtreeInsertMode::Replace);
}

Result<bool> IndexBtreeWriter::InsertIfAbsentEncoded(ByteView record) {
  return InsertEncodedRecord(record, btree_internal::BtreeInsertMode::KeepExisting);
}

Result<bool> IndexBtreeWriter::InsertEncodedRecord(ByteView record,
                                                   btree_internal::BtreeInsertMode mode) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;  // BYTE_VECTOR_RESIZABLE_SCRATCH
  return cursor->InsertIndexRecord(record, mode, scratch, core_->workspace());
}

class IndexBtreeAppendCursor::Impl final : public btree_internal::RetainedMutationCursorState {
 public:
  using RetainedMutationCursorState::RetainedMutationCursorState;

  [[nodiscard]] static Result<std::unique_ptr<Impl>> Create(
      std::shared_ptr<btree_internal::BtreeWriterCore> core, PageNumber root_page,
      btree_internal::BtreeWriterCore::RootValidation validation,
      IndexComparisonInfo comparison_info) {
    auto impl = RetainedMutationCursorState::Create<Impl>(std::move(core), root_page, validation,
                                                          std::move(comparison_info));
    if (!impl.has_value()) {
      return std::unexpected(std::move(impl.error()));
    }
    auto& cursor = (*impl)->cursor_;
    if (!cursor.has_value()) {
      return std::unexpected(Misuse("retained append cursor was not initialized"));
    }
    auto prepared = cursor->BeginIndexAppend();
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
    return impl;
  }
};

Result<IndexBtreeAppendCursor> IndexBtreeWriter::OpenAppendCursor() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto impl = IndexBtreeAppendCursor::Impl::Create(
      core_, root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_},
      comparison_info_);
  if (!impl.has_value()) {
    return std::unexpected(std::move(impl.error()));
  }
  return IndexBtreeAppendCursor{std::move(*impl)};
}

IndexBtreeAppendCursor::IndexBtreeAppendCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
IndexBtreeAppendCursor::IndexBtreeAppendCursor(IndexBtreeAppendCursor&&) noexcept = default;
IndexBtreeAppendCursor& IndexBtreeAppendCursor::operator=(IndexBtreeAppendCursor&&) noexcept =
    default;
IndexBtreeAppendCursor::~IndexBtreeAppendCursor() = default;

Status IndexBtreeAppendCursor::AppendSorted(const RecordView& record) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("index append cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return valid;
  }
  if (impl_->core_->record_options().schema_format == RecordSchemaFormat::Four) {
    if (record.field_count() != impl_->cursor_->IndexColumns().size()) {
      return std::unexpected(Misuse("index append record does not match its physical metadata"));
    }
    auto fast = impl_->cursor_->TryFastAppendIndexLeaf(record.encoded());
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (*fast) {
      return {};
    }
    return impl_->ApplyMutation([this, &record] {
      return impl_->cursor_->AppendIndexRecord(record, impl_->core_->workspace());
    });
  }
  auto checked = RecordView::Parse(record.encoded(), impl_->core_->record_options());
  if (!checked.has_value()) {
    return std::unexpected(std::move(checked.error()));
  }
  if (checked->field_count() != impl_->cursor_->IndexColumns().size()) {
    return std::unexpected(Misuse("index append record does not match its physical metadata"));
  }
  auto fast = impl_->cursor_->TryFastAppendIndexLeaf(checked->encoded());
  if (!fast.has_value()) {
    return std::unexpected(std::move(fast.error()));
  }
  if (*fast) {
    return {};
  }
  return impl_->ApplyMutation([this, &checked] {
    return impl_->cursor_->AppendIndexRecord(*checked, impl_->core_->workspace());
  });
}

Status IndexBtreeAppendCursor::AppendSortedEncoded(ByteView encoded,
                                                   std::size_t expected_field_count) {
  if (impl_ == nullptr || !impl_->cursor_.has_value()) {
    return std::unexpected(Misuse("index append cursor is moved from"));
  }
  auto valid = impl_->Validate();
  if (!valid.has_value()) {
    return valid;
  }
  if (impl_->core_->record_options().schema_format == RecordSchemaFormat::Four &&
      expected_field_count == impl_->cursor_->IndexColumns().size()) {
    auto fast = impl_->cursor_->TryFastAppendIndexLeaf(encoded);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (*fast) {
      return {};
    }
  }
  auto parsed = RecordView::Parse(encoded, impl_->core_->record_options());
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  return AppendSorted(*parsed);
}

Result<bool> IndexBtreeWriter::ContainsEncoded(ByteView key) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto key_view = RecordView::Parse(key, core_->record_options());
  if (!key_view.has_value()) {
    return std::unexpected(std::move(key_view.error()));
  }
  if (key_view->field_count() < comparison_info_.columns().size()) {
    return std::unexpected(
        Misuse("encoded index key has fewer fields than its comparison metadata"));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto seek = cursor->SeekIndexRecord(*key_view, scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  return seek->exact;
}

Status IndexBtreeWriter::ReplaceEncoded(ByteView record) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  auto record_view = RecordView::Parse(record, core_->record_options());
  if (!record_view.has_value()) {
    return std::unexpected(std::move(record_view.error()));
  }
  if (record_view->field_count() < comparison_info_.columns().size()) {
    return std::unexpected(Misuse("encoded index record has fewer fields than its comparison key"));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto seek = cursor->SeekIndexRecord(*record_view, scratch);
  if (!seek.has_value()) {
    return std::unexpected(std::move(seek.error()));
  }
  if (!seek->exact) {
    return std::unexpected(NotFound("encoded index key does not exist"));
  }
  auto replaced = cursor->InsertIndexRecord(record, btree_internal::BtreeInsertMode::Replace,
                                            scratch, core_->workspace());
  return replaced.has_value() ? Status{} : Status{std::unexpected(std::move(replaced.error()))};
}

IndexBtreeWriter::FastMutationStatus IndexBtreeWriter::TryDeleteFast(
    std::span<const SqlValue> values) noexcept {
  if (core_ == nullptr || values.size() != comparison_info_.columns().size() ||
      !core_->ValidateRootFast(
          root_page_, {.incarnation = incarnation_, .statement_epoch = statement_epoch_})) {
    return FastMutationStatus::Fallback;
  }
  return core_->TryFastIndexLeafDeleteBorrowOnly(root_page_, values, comparison_info_);
}

Result<bool> IndexBtreeWriter::Delete(std::span<const SqlValue> values) {
  const FastMutationStatus fast = TryDeleteFast(values);
  if (fast == FastMutationStatus::Done) {
    return true;
  }
  if (fast == FastMutationStatus::NotFound) {
    return false;
  }
  return DeleteSlow(values);
}

Result<bool> IndexBtreeWriter::DeleteSlow(std::span<const SqlValue> values) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  if (values.size() != comparison_info_.columns().size()) {
    return std::unexpected(Misuse("index values do not match comparison metadata"));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto deleted = cursor->DeleteIndex(values, scratch, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

Result<bool> IndexBtreeWriter::DeleteEncoded(ByteView record) {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  std::vector<std::byte> scratch;
  auto deleted = cursor->DeleteIndexRecord(record, scratch, core_->workspace());
  if (!deleted.has_value()) {
    return deleted.error().code() == ErrorCode::NotFound
               ? Result<bool>{false}
               : Result<bool>{std::unexpected(std::move(deleted.error()))};
  }
  return true;
}

Result<bool> IndexBtreeWriter::DeleteLast() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  btree_internal::MutationPageOwner owner{core_->pager(), &core_->database()};
  auto cursor = core_->OpenIndexCursor(owner, root_page_, comparison_info_);
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  return cursor->DeleteLastIndex(core_->workspace());
}

Result<std::uint64_t> IndexBtreeWriter::Clear() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->ClearRoot(root_page_, *geometry);
}

Status IndexBtreeWriter::Drop() {
  if (auto valid = ValidateIndexWriterHandle(core_, root_page_, incarnation_, statement_epoch_);
      !valid.has_value()) {
    return valid;
  }
  auto geometry = core_->geometry();
  if (!geometry.has_value()) {
    return std::unexpected(std::move(geometry.error()));
  }
  return core_->DropRoot(root_page_, *geometry);
}

}  // namespace modern_sqlite
