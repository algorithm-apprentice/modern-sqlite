#ifndef MODERN_SQLITE_FORMAT_RECORD_CODEC_HPP_
#define MODERN_SQLITE_FORMAT_RECORD_CODEC_HPP_

#include <bit>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

namespace record_codec_detail {
class ValidatedRecordAccess;
}  // namespace record_codec_detail

using RecordSchemaFormat = DatabaseSchemaFormat;
inline constexpr std::uint32_t kVariableSerialTypeBase = 12U;

struct RecordCodecOptions {
  RecordSchemaFormat schema_format = RecordSchemaFormat::kFour;
};

class RecordSerialType final {
 public:
  [[nodiscard]] constexpr std::uint64_t code() const noexcept { return code_; }
  [[nodiscard]] constexpr ByteCount payload_size() const noexcept { return payload_size_; }
  [[nodiscard]] constexpr SqlValueType value_type() const noexcept { return value_type_; }

 private:
  friend Result<RecordSerialType> SelectRecordSerialType(const SqlValue&, RecordCodecOptions);
  friend Result<RecordSerialType> InterpretRecordSerialType(std::uint64_t, RecordCodecOptions);

  constexpr RecordSerialType(std::uint64_t code, ByteCount payload_size,
                             SqlValueType value_type) noexcept
      : code_(code), payload_size_(payload_size), value_type_(value_type) {}

  std::uint64_t code_;
  ByteCount payload_size_;
  SqlValueType value_type_;
};

[[nodiscard]] Result<RecordSerialType> SelectRecordSerialType(const SqlValue& value,
                                                              RecordCodecOptions options = {});
[[nodiscard]] Result<RecordSerialType> InterpretRecordSerialType(std::uint64_t code,
                                                                 RecordCodecOptions options = {});

class RecordFieldView final {
 public:
  RecordFieldView() noexcept = default;

  // Consumes one native Column field, not a complete persistent record.
  [[nodiscard]] static Result<RecordFieldView> ParseColumn(std::uint32_t serial_type,
                                                           ByteView payload) noexcept;
  [[nodiscard]] SqlValueType type() const noexcept;
  [[nodiscard]] std::optional<std::int64_t> integer_value() const noexcept;
  [[nodiscard]] std::optional<double> real_value() const noexcept;
  [[nodiscard]] std::optional<Utf8View> text_value() const noexcept;
  [[nodiscard]] std::optional<ByteView> blob_value() const noexcept;
  [[nodiscard]] SqlValue ToOwned() const;
  // Reuses caller storage; returned byte views borrow it until modification or move.
  [[nodiscard]] Result<RecordFieldView> CopyTo(ByteBuffer& storage) const;

 private:
  friend class RecordCursor;

  explicit RecordFieldView(std::int64_t value) noexcept;
  explicit RecordFieldView(double value) noexcept;
  explicit RecordFieldView(Utf8View value) noexcept;
  explicit RecordFieldView(ByteView value) noexcept;
  [[nodiscard]] static RecordFieldView DecodePayload(std::uint64_t serial_type,
                                                     ByteView payload) noexcept;

  using Storage = std::variant<std::monostate, std::int64_t, double, Utf8View, ByteView>;
  Storage storage_;
};

[[nodiscard]] std::weak_ordering CompareRecordFields(const RecordFieldView& left,
                                                     const RecordFieldView& right,
                                                     const Collation& collation);

class RecordCursor final {
 public:
  [[nodiscard]] std::optional<RecordFieldView> Next() noexcept;
  [[nodiscard]] std::size_t remaining() const noexcept { return remaining_fields_; }

 private:
  friend class RecordView;
  friend class RecordPrefixView;

  RecordCursor(ByteView encoded, std::size_t header_offset, std::size_t header_end,
               std::size_t body_offset, std::size_t field_count) noexcept
      : encoded_(encoded),
        header_offset_(header_offset),
        header_end_(header_end),
        body_offset_(body_offset),
        remaining_fields_(field_count) {}

  ByteView encoded_;
  std::size_t header_offset_;
  std::size_t header_end_;
  std::size_t body_offset_;
  std::size_t remaining_fields_;
};

// Borrows one complete immutable encoded record. The encoded bytes must
// outlive the view and every cursor or field view derived from it.
class RecordView final {
 public:
  [[nodiscard]] static Result<RecordView> Parse(ByteView encoded, RecordCodecOptions options = {});

  [[nodiscard]] ByteView encoded() const noexcept { return encoded_; }
  [[nodiscard]] ByteCount header_size() const noexcept { return ByteCount{header_end_}; }
  [[nodiscard]] std::size_t field_count() const noexcept { return field_count_; }
  [[nodiscard]] RecordCursor cursor() const noexcept;
  [[nodiscard]] Result<RecordFieldView> field(std::size_t index) const;

 private:
  friend class record_codec_detail::ValidatedRecordAccess;

  RecordView(ByteView encoded, std::size_t header_offset, std::size_t header_end,
             std::size_t field_count) noexcept
      : encoded_(encoded),
        header_offset_(header_offset),
        header_end_(header_end),
        field_count_(field_count) {}

  ByteView encoded_;
  std::size_t header_offset_;
  std::size_t header_end_;
  std::size_t field_count_;
};

// Borrows the complete header and available initial field payloads of a
// record with a known full size. The bytes must outlive all derived views.
class RecordPrefixView final {
 public:
  [[nodiscard]] static Result<ByteCount> RequiredHeaderSize(ByteView initial,
                                                            ByteCount complete_size,
                                                            RecordCodecOptions options = {});
  [[nodiscard]] static Result<ByteCount> RequiredPrefixSize(ByteView header,
                                                            ByteCount complete_size,
                                                            std::size_t requested_fields,
                                                            RecordCodecOptions options = {});
  [[nodiscard]] static Result<RecordPrefixView> Parse(ByteView encoded, ByteCount complete_size,
                                                      std::size_t requested_fields,
                                                      RecordCodecOptions options = {});

  [[nodiscard]] ByteView encoded() const noexcept { return encoded_; }
  [[nodiscard]] ByteCount header_size() const noexcept { return ByteCount{header_end_}; }
  [[nodiscard]] std::size_t field_count() const noexcept { return available_fields_; }
  [[nodiscard]] std::size_t complete_field_count() const noexcept { return complete_fields_; }
  [[nodiscard]] RecordCursor cursor() const noexcept;

 private:
  RecordPrefixView(ByteView encoded, std::size_t header_offset, std::size_t header_end,
                   std::size_t available_fields, std::size_t complete_fields) noexcept
      : encoded_(encoded),
        header_offset_(header_offset),
        header_end_(header_end),
        available_fields_(available_fields),
        complete_fields_(complete_fields) {}

  ByteView encoded_;
  std::size_t header_offset_;
  std::size_t header_end_;
  std::size_t available_fields_;
  std::size_t complete_fields_;
};

struct RecordColumnField {
  std::uint32_t serial_type;
  ByteOffset offset;
  ByteCount size;

  [[nodiscard]] SqlValueType type() const noexcept;
};

enum class FastRecordScalarKind : std::uint8_t {
  kFallback,
  kMissing,
  kNull,
  kInteger,
  kReal,
  kText,
  kBlob,
};

struct FastRecordScalar {
  FastRecordScalarKind kind = FastRecordScalarKind::kFallback;
  std::int64_t integer_value = 0;
  double real_value = 0.0;
  ByteView bytes_value{};
};

class RecordColumnLayout final {
 public:
  RecordColumnLayout() = default;
  RecordColumnLayout(const RecordColumnLayout&) = delete;
  RecordColumnLayout& operator=(const RecordColumnLayout&) = delete;
  RecordColumnLayout(RecordColumnLayout&&) noexcept = default;
  RecordColumnLayout& operator=(RecordColumnLayout&&) noexcept = default;

  [[nodiscard]] Status Prepare(std::size_t field_count) noexcept;
  [[nodiscard]] std::size_t prepared_field_count() const noexcept { return fields_.size(); }
  void Invalidate() noexcept {
    payload_size_ = 0;
    header_size_ = 0;
    header_offset_ = 0;
    data_offset_ = 0;
    parsed_fields_ = 0;
    ready_ = false;
  }
  [[nodiscard]] Status Reset(ByteView initial, ByteCount complete_size,
                             RecordCodecOptions options = {}) noexcept;
  [[nodiscard]] ByteCount header_size() const noexcept { return ByteCount{header_size_}; }
  [[nodiscard]] bool needs_header(std::size_t field) const noexcept {
    return ready_ && parsed_fields_ <= field && header_offset_ < header_size_;
  }
  [[nodiscard]] Result<std::optional<RecordColumnField>> field(std::size_t index,
                                                               ByteView header) noexcept;
  // Zero-Result fast path for inline local scalar columns (NULL/INTEGER/REAL) with 1-byte header
  // and 1-byte serial types. Returns kFallback on any multi-byte varint, TEXT/BLOB, or anomaly so
  // the caller can defer to Reset()+field() for full validation and error reporting.
  [[nodiscard]] FastRecordScalar TryReadLocalScalar(ByteView local_payload, std::size_t index,
                                                    bool already_reset,
                                                    bool allow_format4_ints = true) noexcept {
    const std::byte* const base = local_payload.data();
    const std::size_t len = local_payload.size();
    if (!already_reset) {
      if (len < 2U || len > std::numeric_limits<std::uint32_t>::max()) {
        return {};
      }
      const std::uint8_t hdr = std::to_integer<std::uint8_t>(base[0]);
      if (hdr >= 0x80U || hdr < 2U || hdr > len) {
        return {};
      }
      payload_size_ = static_cast<std::uint32_t>(len);
      header_size_ = hdr;
      header_offset_ = 1U;
      data_offset_ = hdr;
      parsed_fields_ = 0U;
      ready_ = true;
    } else if (!ready_) {
      return {};
    }
    if (index >= fields_.size()) {
      if (!already_reset) {
        Invalidate();
      }
      return {};
    }
    if (parsed_fields_ <= index && header_offset_ < header_size_) {
      std::uint32_t pos = header_offset_;
      std::uint32_t parsed = parsed_fields_;
      std::uint64_t offset = data_offset_;
      do {
        const std::uint8_t st = std::to_integer<std::uint8_t>(base[pos]);
        if (st >= 0x80U || st == 10U || st == 11U ||
            (!allow_format4_ints && (st == 8U || st == 9U))) {
          if (!already_reset) {
            Invalidate();
          }
          return {};
        }
        std::uint32_t sz = 0U;
        if (st >= 12U) {
          sz = static_cast<std::uint32_t>((st - 12U) >> 1U);
        } else {
          static constexpr std::uint8_t kSizes[10] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
          sz = kSizes[st];
        }
        fields_[parsed] = Entry{.serial_type = st, .offset = static_cast<std::uint32_t>(offset)};
        offset += sz;
        ++pos;
        ++parsed;
      } while (parsed <= index && pos < header_size_);
      if (offset > payload_size_ || (pos == header_size_ && offset != payload_size_)) {
        if (!already_reset) {
          Invalidate();
        }
        return {};
      }
      header_offset_ = pos;
      data_offset_ = static_cast<std::uint32_t>(offset);
      parsed_fields_ = parsed;
    }
    if (parsed_fields_ <= index) {
      return FastRecordScalar{.kind = FastRecordScalarKind::kMissing};
    }
    const Entry& e = fields_[index];
    const std::uint32_t st = e.serial_type;
    if (st == 0U) {
      return FastRecordScalar{.kind = FastRecordScalarKind::kNull};
    }
    if (st == 8U || st == 9U) {
      return FastRecordScalar{
          .kind = FastRecordScalarKind::kInteger,
          .integer_value = static_cast<std::int64_t>(st - 8U),
      };
    }
    if (st <= 6U) {
      const std::byte* const p = base + e.offset;
      std::int64_t v = static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0]));
      const std::uint32_t n = st <= 4U ? st : (st == 5U ? 6U : 8U);
      for (std::uint32_t i = 1U; i < n; ++i) {
        v = static_cast<std::int64_t>((static_cast<std::uint64_t>(v) << 8U) |
                                      std::to_integer<std::uint8_t>(p[i]));
      }
      return FastRecordScalar{.kind = FastRecordScalarKind::kInteger, .integer_value = v};
    }
    if (st == 7U) {
      const std::byte* const p = base + e.offset;
      std::uint64_t bits = 0U;
      for (std::uint32_t i = 0U; i < 8U; ++i) {
        bits = (bits << 8U) | std::to_integer<std::uint8_t>(p[i]);
      }
      const double dv = std::bit_cast<double>(bits);
      if (dv != dv) {
        return FastRecordScalar{.kind = FastRecordScalarKind::kNull};
      }
      return FastRecordScalar{.kind = FastRecordScalarKind::kReal, .real_value = dv};
    }
    if (st >= 12U) {
      const auto byte_len = static_cast<std::size_t>((st - 12U) >> 1U);
      return FastRecordScalar{
          .kind = (st & 1U) != 0U ? FastRecordScalarKind::kText : FastRecordScalarKind::kBlob,
          .bytes_value = ByteView{base + e.offset, byte_len},
      };
    }
    return {};
  }

 private:
  struct Entry {
    std::uint32_t serial_type = 0;
    std::uint32_t offset = 0;
  };

  std::vector<Entry> fields_;
  std::uint32_t payload_size_ = 0;
  std::uint32_t header_size_ = 0;
  std::uint32_t header_offset_ = 0;
  std::uint32_t data_offset_ = 0;
  std::uint32_t parsed_fields_ = 0;
  bool ready_ = false;
};

[[nodiscard]] inline FastRecordScalar TryReadInlineRecordField(
    ByteView encoded, std::size_t index, bool allow_format4_ints = true) noexcept {
  const std::byte* const base = encoded.data();
  const std::size_t len = encoded.size();
  if (len < 2U) {
    return {};
  }
  const std::uint8_t hdr = std::to_integer<std::uint8_t>(base[0]);
  if (hdr >= 0x80U || hdr < 2U || hdr > len) {
    return {};
  }
  if (hdr == 3U && index <= 1U) {
    const std::uint8_t st0 = std::to_integer<std::uint8_t>(base[1]);
    const std::uint8_t st1 = std::to_integer<std::uint8_t>(base[2]);
    if (static_cast<std::uint8_t>(st0 - 1U) <= 5U && static_cast<std::uint8_t>(st1 - 1U) <= 5U) {
      const std::size_t sz0 = st0 <= 4U ? st0 : static_cast<std::size_t>((st0 - 2U) << 1U);
      const std::size_t sz1 = st1 <= 4U ? st1 : static_cast<std::size_t>((st1 - 2U) << 1U);
      if (3U + sz0 + sz1 != len) {
        return {};
      }
      const std::uint8_t st = index == 0U ? st0 : st1;
      const std::byte* const p = base + (index == 0U ? 3U : 3U + sz0);
      std::int64_t v = 0;
      switch (st) {
        case 1U:
          v = static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0]));
          break;
        case 2U: {
          std::uint16_t raw = 0U;
          std::memcpy(&raw, p, sizeof(raw));
          v = static_cast<std::int16_t>(
              std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
          break;
        }
        case 3U: {
          const auto b0 = static_cast<std::int64_t>(
              static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0])));
          v = std::bit_cast<std::int64_t>(
              (std::bit_cast<std::uint64_t>(b0) << 16U) |
              (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 8U) |
              static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[2])));
          break;
        }
        case 4U: {
          std::uint32_t raw = 0U;
          std::memcpy(&raw, p, sizeof(raw));
          v = static_cast<std::int32_t>(
              std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
          break;
        }
        case 5U: {
          const auto b0 = static_cast<std::int64_t>(
              static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0])));
          std::uint32_t low = 0U;
          std::memcpy(&low, p + 2U, sizeof(low));
          const std::uint32_t low_be =
              std::endian::native == std::endian::little ? std::byteswap(low) : low;
          v = std::bit_cast<std::int64_t>(
              (std::bit_cast<std::uint64_t>(b0) << 40U) |
              (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 32U) |
              static_cast<std::uint64_t>(low_be));
          break;
        }
        default: {
          std::uint64_t raw = 0U;
          std::memcpy(&raw, p, sizeof(raw));
          v = std::bit_cast<std::int64_t>(
              std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
          break;
        }
      }
      return FastRecordScalar{.kind = FastRecordScalarKind::kInteger, .integer_value = v};
    }
  }
  std::size_t pos = 1U;
  std::size_t offset = hdr;
  std::size_t field = 0U;
  while (pos < hdr) {
    const std::uint8_t st = std::to_integer<std::uint8_t>(base[pos]);
    if (st >= 0x80U || st == 10U || st == 11U || (!allow_format4_ints && (st == 8U || st == 9U))) {
      return {};
    }
    std::size_t sz = 0U;
    if (st >= 12U) {
      sz = static_cast<std::size_t>((st - 12U) >> 1U);
    } else {
      static constexpr std::uint8_t kSizes[10] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
      sz = kSizes[st];
    }
    if (offset + sz > len || (pos + 1U == hdr && offset + sz != len)) {
      return {};
    }
    if (field == index) {
      if (st == 0U) {
        return FastRecordScalar{.kind = FastRecordScalarKind::kNull};
      }
      if (st == 8U || st == 9U) {
        return FastRecordScalar{
            .kind = FastRecordScalarKind::kInteger,
            .integer_value = static_cast<std::int64_t>(st - 8U),
        };
      }
      if (st <= 6U) {
        const std::byte* const p = base + offset;
        std::int64_t v = 0;
        switch (st) {
          case 1U:
            v = static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0]));
            break;
          case 2U: {
            std::uint16_t raw = 0U;
            std::memcpy(&raw, p, sizeof(raw));
            const std::uint16_t be =
                std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
            v = static_cast<std::int16_t>(be);
            break;
          }
          case 3U: {
            const auto b0 = static_cast<std::int64_t>(
                static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0])));
            const std::uint64_t u =
                (std::bit_cast<std::uint64_t>(b0) << 16U) |
                (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 8U) |
                static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[2]));
            v = std::bit_cast<std::int64_t>(u);
            break;
          }
          case 4U: {
            std::uint32_t raw = 0U;
            std::memcpy(&raw, p, sizeof(raw));
            const std::uint32_t be =
                std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
            v = static_cast<std::int32_t>(be);
            break;
          }
          case 5U: {
            const auto b0 = static_cast<std::int64_t>(
                static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0])));
            std::uint32_t low = 0U;
            std::memcpy(&low, p + 2U, sizeof(low));
            const std::uint32_t low_be =
                std::endian::native == std::endian::little ? std::byteswap(low) : low;
            const std::uint64_t u =
                (std::bit_cast<std::uint64_t>(b0) << 40U) |
                (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[1])) << 32U) |
                static_cast<std::uint64_t>(low_be);
            v = std::bit_cast<std::int64_t>(u);
            break;
          }
          default: {
            std::uint64_t raw = 0U;
            std::memcpy(&raw, p, sizeof(raw));
            const std::uint64_t be =
                std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
            v = std::bit_cast<std::int64_t>(be);
            break;
          }
        }
        return FastRecordScalar{.kind = FastRecordScalarKind::kInteger, .integer_value = v};
      }
      if (st == 7U) {
        std::uint64_t raw = 0U;
        std::memcpy(&raw, base + offset, sizeof(raw));
        const std::uint64_t bits =
            std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
        const double dv = std::bit_cast<double>(bits);
        if (dv != dv) {
          return FastRecordScalar{.kind = FastRecordScalarKind::kNull};
        }
        return FastRecordScalar{.kind = FastRecordScalarKind::kReal, .real_value = dv};
      }
      return FastRecordScalar{
          .kind = (st & 1U) != 0U ? FastRecordScalarKind::kText : FastRecordScalarKind::kBlob,
          .bytes_value = ByteView{base + offset, sz},
      };
    }
    offset += sz;
    ++pos;
    ++field;
  }
  return {};
}

[[nodiscard]] inline bool TryDecodeTwoInt64Record(ByteView encoded, std::int64_t& first_out,
                                                  std::int64_t& second_out,
                                                  bool allow_format4_ints = true) noexcept {
  const std::size_t len = encoded.size();
  if (len < 3U) {
    return false;
  }
  const std::byte* const base = encoded.data();
  if (std::to_integer<std::uint8_t>(base[0]) != 3U) {
    return false;
  }
  const std::uint8_t st0 = std::to_integer<std::uint8_t>(base[1]);
  const std::uint8_t st1 = std::to_integer<std::uint8_t>(base[2]);
  const auto is_fast_int = [allow_format4_ints](std::uint8_t st) noexcept -> bool {
    return (st >= 1U && st <= 6U) || (allow_format4_ints && (st == 8U || st == 9U));
  };
  if (!is_fast_int(st0) || !is_fast_int(st1)) {
    return false;
  }
  static constexpr std::uint8_t kSizes[10] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
  const std::size_t sz0 = kSizes[st0];
  const std::size_t sz1 = kSizes[st1];
  if (3U + sz0 + sz1 != len) {
    return false;
  }
  const auto decode_int = [](const std::byte* p, std::uint8_t st,
                             std::size_t sz) noexcept -> std::int64_t {
    if (st == 8U || st == 9U) {
      return static_cast<std::int64_t>(st - 8U);
    }
    std::int64_t v = static_cast<std::int8_t>(std::to_integer<std::uint8_t>(p[0]));
    for (std::size_t i = 1U; i < sz; ++i) {
      v = static_cast<std::int64_t>((static_cast<std::uint64_t>(v) << 8U) |
                                    std::to_integer<std::uint8_t>(p[i]));
    }
    return v;
  };
  first_out = decode_int(base + 3U, st0, sz0);
  second_out = decode_int(base + 3U + sz0, st1, sz1);
  return true;
}

[[nodiscard]] Result<ByteCount> EncodedRecordSize(std::span<const SqlValue> values,
                                                  RecordCodecOptions options = {});
[[nodiscard]] Result<ByteCount> EncodeRecordInto(std::span<const SqlValue> values,
                                                 MutableByteView destination,
                                                 RecordCodecOptions options = {});
[[nodiscard]] Result<ByteBuffer> EncodeRecord(std::span<const SqlValue> values,
                                              RecordCodecOptions options = {});
[[nodiscard]] Result<std::vector<SqlValue>> DecodeRecord(ByteView encoded,
                                                         RecordCodecOptions options = {});

enum class IndexSortDirection : std::uint8_t {
  kAscending,
  kDescending,
};

enum class IndexNullPlacement : std::uint8_t {
  kFirst,
  kLast,
};

class IndexColumnOrder final {
 public:
  IndexColumnOrder() noexcept : IndexColumnOrder(BinaryCollation()) {}

  explicit IndexColumnOrder(const Collation& collation,
                            IndexSortDirection direction = IndexSortDirection::kAscending,
                            IndexNullPlacement null_placement = IndexNullPlacement::kFirst) noexcept
      : collation_(&collation), direction_(direction), null_placement_(null_placement) {}

  [[nodiscard]] const Collation& collation() const noexcept { return *collation_; }
  [[nodiscard]] IndexSortDirection direction() const noexcept { return direction_; }
  [[nodiscard]] IndexNullPlacement null_placement() const noexcept { return null_placement_; }

 private:
  // The referenced collation must outlive every comparison using this value.
  const Collation* collation_;
  IndexSortDirection direction_;
  IndexNullPlacement null_placement_;
};

struct RecordValueComparisonKey {
  std::uint32_t field_index;
  IndexColumnOrder ordering;
};

// Native KeyInfo counts are independent of the supplied operational order prefix.
struct IndexKeyShape {
  std::size_t key_field_count;
  std::size_t all_field_count;
};

class IndexComparisonInfo final {
 public:
  [[nodiscard]] static Result<IndexComparisonInfo> CopyOf(
      std::span<const IndexColumnOrder> columns);
  [[nodiscard]] static Result<IndexComparisonInfo> CopyOf(std::span<const IndexColumnOrder> columns,
                                                          IndexKeyShape shape);

  IndexComparisonInfo(const IndexComparisonInfo&) noexcept = default;
  IndexComparisonInfo& operator=(const IndexComparisonInfo&) noexcept = default;
  IndexComparisonInfo(IndexComparisonInfo&& other) noexcept;
  IndexComparisonInfo& operator=(IndexComparisonInfo&& other) noexcept;
  ~IndexComparisonInfo() = default;

  [[nodiscard]] std::span<const IndexColumnOrder> columns() const noexcept {
    return column_count_ == 0U ? std::span<const IndexColumnOrder>{}
                               : std::span<const IndexColumnOrder>{columns_.get(), column_count_};
  }
  [[nodiscard]] std::span<const IndexColumnOrder> all_columns() const noexcept {
    return all_field_count_ == 0U
               ? std::span<const IndexColumnOrder>{}
               : std::span<const IndexColumnOrder>{columns_.get(), all_field_count_};
  }
  [[nodiscard]] std::size_t key_field_count() const noexcept { return key_field_count_; }
  [[nodiscard]] std::size_t all_field_count() const noexcept { return all_field_count_; }

 private:
  IndexComparisonInfo(std::shared_ptr<const IndexColumnOrder[]> columns, std::size_t column_count,
                      IndexKeyShape shape) noexcept
      : columns_(std::move(columns)),
        column_count_(column_count),
        key_field_count_(static_cast<std::uint16_t>(shape.key_field_count)),
        all_field_count_(static_cast<std::uint16_t>(shape.all_field_count)) {}

  std::shared_ptr<const IndexColumnOrder[]> columns_;
  std::size_t column_count_;
  std::uint16_t key_field_count_;
  std::uint16_t all_field_count_;
};

// Field byte views borrow the encoded input until it is changed or destroyed.
class UnpackedIndexRecord final {
 public:
  [[nodiscard]] static Result<UnpackedIndexRecord> Decode(ByteView encoded,
                                                          const IndexComparisonInfo& info,
                                                          RecordCodecOptions options = {});

  UnpackedIndexRecord(const UnpackedIndexRecord&) = delete;
  UnpackedIndexRecord& operator=(const UnpackedIndexRecord&) = delete;
  UnpackedIndexRecord(UnpackedIndexRecord&& other) noexcept;
  UnpackedIndexRecord& operator=(UnpackedIndexRecord&& other) noexcept;
  ~UnpackedIndexRecord() = default;

  [[nodiscard]] std::span<const RecordFieldView> fields() const noexcept {
    return field_count_ == 0U ? std::span<const RecordFieldView>{}
                              : std::span<const RecordFieldView>{fields_.get(), field_count_};
  }

 private:
  UnpackedIndexRecord(std::unique_ptr<RecordFieldView[]> fields, std::size_t count) noexcept
      : fields_(std::move(fields)), field_count_(count) {}

  std::unique_ptr<RecordFieldView[]> fields_;
  std::size_t field_count_;
};

enum class EqualPrefixResult : std::uint8_t {
  // Ordering of the encoded record relative to an equivalent search prefix.
  kLess,
  kEquivalent,
  kGreater,
};

struct IndexKeyComparison {
  std::weak_ordering ordering;
  bool equivalent_prefix;
};

[[nodiscard]] Result<std::weak_ordering> CompareRecordPrefixes(
    const RecordView& left, const RecordView& right, std::span<const IndexColumnOrder> columns);
[[nodiscard]] Result<std::weak_ordering> CompareRecordPrefixes(
    const RecordPrefixView& left, const RecordView& right,
    std::span<const IndexColumnOrder> columns);
[[nodiscard]] Result<std::weak_ordering> CompareRecordValues(
    std::span<const SqlValue> left, std::span<const SqlValue> right,
    std::span<const RecordValueComparisonKey> keys);

[[nodiscard]] Result<IndexKeyComparison> CompareIndexRecord(
    const RecordView& record, std::span<const SqlValue> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::kEquivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareIndexRecord(
    const RecordPrefixView& record, std::span<const SqlValue> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::kEquivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareIndexRecord(
    const RecordView& record, std::span<const RecordFieldView> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::kEquivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareIndexRecord(
    const RecordPrefixView& record, std::span<const RecordFieldView> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::kEquivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareEncodedIndexRecord(
    ByteView encoded, std::span<const SqlValue> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::kEquivalent,
    RecordCodecOptions options = {});

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_FORMAT_RECORD_CODEC_HPP_
