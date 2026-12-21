#ifndef MODERN_SQLITE_FORMAT_RECORD_CODEC_HPP_
#define MODERN_SQLITE_FORMAT_RECORD_CODEC_HPP_

#include <array>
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
  RecordSchemaFormat schema_format = RecordSchemaFormat::Four;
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

struct RecordIntSpec {
  std::uint8_t serial_type = 0;
  std::uint8_t byte_len = 0;
};

[[nodiscard]] constexpr std::uint8_t RecordSmallSerialTypeByteSize(
    std::uint8_t serial_type) noexcept {
  constexpr std::array<std::uint8_t, 12> kSizes{0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0};
  return serial_type < kSizes.size() ? kSizes[serial_type] : 0U;
}

[[nodiscard]] constexpr bool IsRecordIntSerialType(std::uint8_t serial_type,
                                                   bool allow_const_ints = true) noexcept {
  return (serial_type >= 1U && serial_type <= 6U) ||
         (allow_const_ints && (serial_type == 8U || serial_type == 9U));
}

[[nodiscard]] constexpr RecordIntSpec SelectRecordIntSpec(std::int64_t value,
                                                          bool allow_const_ints = true) noexcept {
  if (allow_const_ints) {
    if (value == 0) {
      return RecordIntSpec{.serial_type = 8U, .byte_len = 0U};
    }
    if (value == 1) {
      return RecordIntSpec{.serial_type = 9U, .byte_len = 0U};
    }
  }
  const auto bits = static_cast<std::uint64_t>(value);
  const std::uint64_t magnitude = value < 0 ? ~bits : bits;
  if (magnitude <= 127U) {
    return RecordIntSpec{.serial_type = 1U, .byte_len = 1U};
  }
  if (magnitude <= 32767U) {
    return RecordIntSpec{.serial_type = 2U, .byte_len = 2U};
  }
  if (magnitude <= 8388607U) {
    return RecordIntSpec{.serial_type = 3U, .byte_len = 3U};
  }
  if (magnitude <= 2147483647U) {
    return RecordIntSpec{.serial_type = 4U, .byte_len = 4U};
  }
  if (magnitude <= 140737488355327ULL) {
    return RecordIntSpec{.serial_type = 5U, .byte_len = 6U};
  }
  return RecordIntSpec{.serial_type = 6U, .byte_len = 8U};
}

[[nodiscard]] inline std::int64_t DecodeRecordSignedInt(const std::byte* data,
                                                        std::uint8_t serial_type) noexcept {
  switch (serial_type) {
    case 1U:
      return static_cast<std::int8_t>(std::to_integer<std::uint8_t>(data[0]));
    case 2U: {
      std::uint16_t raw = 0U;
      std::memcpy(&raw, data, sizeof(raw));
      return static_cast<std::int16_t>(
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
    }
    case 3U: {
      const auto b0 = static_cast<std::int64_t>(
          static_cast<std::int8_t>(std::to_integer<std::uint8_t>(data[0])));
      return std::bit_cast<std::int64_t>(
          (std::bit_cast<std::uint64_t>(b0) << 16U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(data[1])) << 8U) |
          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(data[2])));
    }
    case 4U: {
      std::uint32_t raw = 0U;
      std::memcpy(&raw, data, sizeof(raw));
      return static_cast<std::int32_t>(
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
    }
    case 5U: {
      const auto b0 = static_cast<std::int64_t>(
          static_cast<std::int8_t>(std::to_integer<std::uint8_t>(data[0])));
      std::uint32_t low = 0U;
      std::memcpy(&low, data + 2U, sizeof(low));
      const std::uint32_t low_be =
          std::endian::native == std::endian::little ? std::byteswap(low) : low;
      return std::bit_cast<std::int64_t>(
          (std::bit_cast<std::uint64_t>(b0) << 40U) |
          (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(data[1])) << 32U) |
          static_cast<std::uint64_t>(low_be));
    }
    case 6U: {
      std::uint64_t raw = 0U;
      std::memcpy(&raw, data, sizeof(raw));
      return std::bit_cast<std::int64_t>(
          std::endian::native == std::endian::little ? std::byteswap(raw) : raw);
    }
    case 8U:
      return 0;
    case 9U:
      return 1;
    default:
      return 0;
  }
}

[[nodiscard]] inline std::int64_t DecodeRecordSignedIntFast(ByteView avail_bytes,
                                                            std::uint8_t serial_type) noexcept {
  if (serial_type == 8U || serial_type == 9U) {
    return static_cast<std::int64_t>(serial_type - 8U);
  }
  if (avail_bytes.size() >= 8U && serial_type >= 1U && serial_type <= 6U) {
    constexpr std::uint64_t kRightShifts =
        (56ULL << 8U) | (48ULL << 16U) | (40ULL << 24U) | (32ULL << 32U) | (16ULL << 40U);
    std::uint64_t raw = 0U;
    std::memcpy(&raw, avail_bytes.data(), sizeof(raw));
    const std::uint64_t be = std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
    const auto shift = static_cast<unsigned>((kRightShifts >> (serial_type * 8U)) & 0x3FU);
    return std::bit_cast<std::int64_t>(be) >> shift;
  }
  return DecodeRecordSignedInt(avail_bytes.data(), serial_type);
}

inline void EncodeRecordSignedInt(std::byte* dst, std::int64_t value,
                                  std::uint8_t byte_len) noexcept {
  const auto bits = std::bit_cast<std::uint64_t>(value);
  switch (byte_len) {
    case 0U:
      return;
    case 1U:
      dst[0] = static_cast<std::byte>(bits & 0xFFU);
      return;
    case 2U: {
      const auto u16 = static_cast<std::uint16_t>(bits);
      const std::uint16_t be =
          std::endian::native == std::endian::little ? std::byteswap(u16) : u16;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
    case 3U:
      dst[0] = static_cast<std::byte>((bits >> 16U) & 0xFFU);
      dst[1] = static_cast<std::byte>((bits >> 8U) & 0xFFU);
      dst[2] = static_cast<std::byte>(bits & 0xFFU);
      return;
    case 4U: {
      const auto u32 = static_cast<std::uint32_t>(bits);
      const std::uint32_t be =
          std::endian::native == std::endian::little ? std::byteswap(u32) : u32;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
    case 6U: {
      dst[0] = static_cast<std::byte>((bits >> 40U) & 0xFFU);
      dst[1] = static_cast<std::byte>((bits >> 32U) & 0xFFU);
      const auto low32 = static_cast<std::uint32_t>(bits);
      const std::uint32_t be =
          std::endian::native == std::endian::little ? std::byteswap(low32) : low32;
      std::memcpy(dst + 2U, &be, sizeof(be));
      return;
    }
    default: {
      const std::uint64_t be =
          std::endian::native == std::endian::little ? std::byteswap(bits) : bits;
      std::memcpy(dst, &be, sizeof(be));
      return;
    }
  }
}

[[nodiscard]] inline double DecodeRecordReal(const std::byte* data) noexcept {
  std::uint64_t raw = 0U;
  std::memcpy(&raw, data, sizeof(raw));
  const std::uint64_t bits = std::endian::native == std::endian::little ? std::byteswap(raw) : raw;
  return std::bit_cast<double>(bits);
}

enum class FastRecordScalarKind : std::uint8_t {
  Fallback,
  Missing,
  Null,
  Integer,
  Real,
  Text,
  Blob,
};

struct FastRecordScalar {
  FastRecordScalarKind kind = FastRecordScalarKind::Fallback;
  std::int64_t integer_value = 0;
  double real_value = 0.0;
  ByteView bytes_value{};
};

[[nodiscard]] consteval std::array<std::uint8_t, 256> MakeFastSerialTypeSizeTable(
    bool allow_format4_ints) noexcept {
  std::array<std::uint8_t, 256> table{};
  table.fill(0x80U);
  table[0] = 0U;
  table[1] = 1U;
  table[2] = 2U;
  table[3] = 3U;
  table[4] = 4U;
  table[5] = 6U;
  table[6] = 8U;
  table[7] = 8U;
  if (allow_format4_ints) {
    table[8] = 0U;
    table[9] = 0U;
  }
  for (std::size_t st = 12U; st < 128U; ++st) {
    table[st] = static_cast<std::uint8_t>((st - 12U) >> 1U);
  }
  return table;
}

inline constexpr std::array<std::uint8_t, 256> kFastSerialTypeSizeFmt4 =
    MakeFastSerialTypeSizeTable(true);
inline constexpr std::array<std::uint8_t, 256> kFastSerialTypeSizeFmt1 =
    MakeFastSerialTypeSizeTable(false);

inline constexpr std::uint64_t kFastLocalFieldFallback = std::numeric_limits<std::uint64_t>::max();

class RecordColumnLayout final {
 public:
  RecordColumnLayout() = default;
  RecordColumnLayout(const RecordColumnLayout&) = delete;
  RecordColumnLayout& operator=(const RecordColumnLayout&) = delete;
  RecordColumnLayout(RecordColumnLayout&& other) noexcept
      : inline_fields_(other.inline_fields_),
        overflow_fields_(std::move(other.overflow_fields_)),
        prepared_count_(other.prepared_count_),
        payload_size_(other.payload_size_),
        header_size_(other.header_size_),
        header_offset_(other.header_offset_),
        data_offset_(other.data_offset_),
        parsed_fields_(other.parsed_fields_),
        ready_(other.ready_) {
    other.prepared_count_ = 0U;
    other.Invalidate();
  }
  RecordColumnLayout& operator=(RecordColumnLayout&& other) noexcept {
    if (this != &other) {
      inline_fields_ = other.inline_fields_;
      overflow_fields_ = std::move(other.overflow_fields_);
      prepared_count_ = other.prepared_count_;
      payload_size_ = other.payload_size_;
      header_size_ = other.header_size_;
      header_offset_ = other.header_offset_;
      data_offset_ = other.data_offset_;
      parsed_fields_ = other.parsed_fields_;
      ready_ = other.ready_;
      other.prepared_count_ = 0U;
      other.Invalidate();
    }
    return *this;
  }

  [[nodiscard]] Status Prepare(std::size_t field_count) noexcept;
  [[nodiscard]] std::size_t prepared_field_count() const noexcept { return prepared_count_; }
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
  // Zero-Result fast path for inline local columns (NULL/INTEGER/REAL/TEXT/BLOB) with 1-byte
  // record header and 1- or canonical 2-byte serial types (up to 8185-byte TEXT/BLOBs). Returns
  // FastRecordScalarKind::Fallback on any 3+-byte varint, non-canonical overlong varint, or
  // anomaly so the caller can defer to Reset()+field() for full validation and error reporting.
  [[nodiscard]] FastRecordScalar TryReadLocalScalar(ByteView local_payload, std::size_t index,
                                                    bool already_reset,
                                                    bool allow_format4_ints = true) noexcept {
    if (already_reset && ready_ && index < parsed_fields_ && local_payload.size() == payload_size_)
        [[likely]] {
      const Entry* const entries =
          prepared_count_ <= kInlineFieldCapacity ? inline_fields_.data() : overflow_fields_.data();
      return DecodeLocalEntry(local_payload.data(), entries[index], allow_format4_ints);
    }
    return TryReadLocalScalarSlow(local_payload, index, already_reset, allow_format4_ints);
  }
  // Zero-struct fast path returning packed (offset << 32) | serial_type or kFastLocalFieldFallback.
  [[nodiscard]] std::uint64_t TryLookupLocalField(const std::byte* base, std::size_t len,
                                                  std::size_t index, bool already_reset,
                                                  bool allow_format4_ints = true) noexcept {
    if (already_reset && ready_ && index < parsed_fields_ && len == payload_size_) [[likely]] {
      const Entry e = (prepared_count_ <= kInlineFieldCapacity ? inline_fields_.data()
                                                               : overflow_fields_.data())[index];
      return (static_cast<std::uint64_t>(e.offset) << 32U) |
             static_cast<std::uint64_t>(e.serial_type);
    }
    if (!already_reset) [[likely]] {
      return TryResetAndLookupLocalField(base, len, index, allow_format4_ints);
    }
    return TryResumeLookupLocalField(base, len, index, allow_format4_ints);
  }

 private:
  static constexpr std::size_t kInlineFieldCapacity = 16U;

  struct Entry {
    std::uint32_t serial_type = 0;
    std::uint32_t offset = 0;
  };

  [[nodiscard]] FastRecordScalar DecodeLocalEntry(const std::byte* base, Entry e,
                                                  bool allow_format4_ints) const noexcept {
    const std::uint32_t st = e.serial_type;
    if (st == 0U) {
      return FastRecordScalar{.kind = FastRecordScalarKind::Null};
    }
    if (st <= 6U || (allow_format4_ints && (st == 8U || st == 9U))) {
      return FastRecordScalar{
          .kind = FastRecordScalarKind::Integer,
          .integer_value = DecodeRecordSignedIntFast(
              ByteView{base + e.offset, payload_size_ - e.offset}, static_cast<std::uint8_t>(st)),
      };
    }
    if (st == 7U) {
      const double dv = DecodeRecordReal(base + e.offset);
      if (dv != dv) {
        return FastRecordScalar{.kind = FastRecordScalarKind::Null};
      }
      return FastRecordScalar{.kind = FastRecordScalarKind::Real, .real_value = dv};
    }
    if (st >= 12U) {
      const auto byte_len = static_cast<std::size_t>((st - 12U) >> 1U);
      if (e.offset <= payload_size_ && byte_len <= payload_size_ - e.offset) [[likely]] {
        return FastRecordScalar{
            .kind = (st & 1U) != 0U ? FastRecordScalarKind::Text : FastRecordScalarKind::Blob,
            .bytes_value = ByteView{base + e.offset, byte_len},
        };
      }
    }
    return {};
  }

  [[nodiscard]] static bool TryDecodeFastSerialType(const std::byte* base, std::uint32_t pos,
                                                    std::uint32_t hdr,
                                                    const std::array<std::uint8_t, 256>& size_lut,
                                                    std::uint32_t& st_out, std::uint32_t& sz_out,
                                                    std::uint32_t& next_pos_out) noexcept {
    const std::uint8_t b0 = std::to_integer<std::uint8_t>(base[pos]);
    const std::uint8_t sz0 = size_lut[b0];
    if ((sz0 & 0x80U) == 0U) [[likely]] {
      st_out = b0;
      sz_out = sz0;
      next_pos_out = pos + 1U;
      return true;
    }
    // Canonical 2-byte varint serial type (>= 128, covering 58..8185-byte TEXT/BLOBs).
    // Reject b0 == 0x80 (non-canonical overlong encoding of < 128) and 3+-byte varints to fallback.
    if (b0 > 0x80U && pos + 1U < hdr) {
      const std::uint8_t b1 = std::to_integer<std::uint8_t>(base[pos + 1U]);
      if (b1 < 0x80U) [[likely]] {
        const std::uint32_t st2 = (static_cast<std::uint32_t>(b0 & 0x7FU) << 7U) | b1;
        st_out = st2;
        sz_out = (st2 - 12U) >> 1U;
        next_pos_out = pos + 2U;
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] FastRecordScalar TryReadLocalScalarSlow(ByteView local_payload, std::size_t index,
                                                        bool already_reset,
                                                        bool allow_format4_ints) noexcept {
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
    } else if (!ready_ || len != payload_size_) {
      return {};
    }
    if (index >= prepared_count_) {
      if (!already_reset) {
        Invalidate();
      }
      return {};
    }
    Entry* const entries =
        prepared_count_ <= kInlineFieldCapacity ? inline_fields_.data() : overflow_fields_.data();
    if (parsed_fields_ <= index && header_offset_ < header_size_) {
      const auto& size_lut = allow_format4_ints ? kFastSerialTypeSizeFmt4 : kFastSerialTypeSizeFmt1;
      std::uint32_t pos = header_offset_;
      std::uint32_t parsed = parsed_fields_;
      std::uint64_t offset = data_offset_;
      const auto limit = static_cast<std::uint32_t>(prepared_count_);
      while (pos < header_size_ && parsed < limit) {
        std::uint32_t st = 0U;
        std::uint32_t sz = 0U;
        std::uint32_t next_pos = 0U;
        if (!TryDecodeFastSerialType(base, pos, header_size_, size_lut, st, sz, next_pos))
            [[unlikely]] {
          break;
        }
        entries[parsed] = Entry{.serial_type = st, .offset = static_cast<std::uint32_t>(offset)};
        offset += sz;
        pos = next_pos;
        ++parsed;
      }
      if (offset > payload_size_ || (pos == header_size_ && offset != payload_size_) ||
          (parsed <= index && pos < header_size_)) [[unlikely]] {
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
      return FastRecordScalar{.kind = FastRecordScalarKind::Missing};
    }
    return DecodeLocalEntry(base, entries[index], allow_format4_ints);
  }

  [[nodiscard]] std::uint64_t TryResetAndLookupLocalField(const std::byte* base, std::size_t len,
                                                          std::size_t index,
                                                          bool allow_format4_ints) noexcept {
    if (len < 2U || len > std::numeric_limits<std::uint32_t>::max() || index >= prepared_count_)
        [[unlikely]] {
      Invalidate();
      return kFastLocalFieldFallback;
    }
    const std::uint8_t hdr = std::to_integer<std::uint8_t>(base[0]);
    if (hdr >= 0x80U || hdr < 2U || hdr > len) [[unlikely]] {
      Invalidate();
      return kFastLocalFieldFallback;
    }
    Entry* const entries =
        prepared_count_ <= kInlineFieldCapacity ? inline_fields_.data() : overflow_fields_.data();
    const auto& size_lut = allow_format4_ints ? kFastSerialTypeSizeFmt4 : kFastSerialTypeSizeFmt1;
    const auto limit = static_cast<std::uint32_t>(prepared_count_);
    std::uint32_t pos = 1U;
    std::uint32_t parsed = 0U;
    std::uint64_t offset = hdr;
    while (pos < hdr && parsed < limit) {
      std::uint32_t st = 0U;
      std::uint32_t sz = 0U;
      std::uint32_t next_pos = 0U;
      if (!TryDecodeFastSerialType(base, pos, hdr, size_lut, st, sz, next_pos)) [[unlikely]] {
        break;
      }
      entries[parsed] = Entry{.serial_type = st, .offset = static_cast<std::uint32_t>(offset)};
      offset += sz;
      pos = next_pos;
      ++parsed;
    }
    if (offset > len || (pos == hdr && offset != len) || (parsed <= index && pos < hdr))
        [[unlikely]] {
      Invalidate();
      return kFastLocalFieldFallback;
    }
    payload_size_ = static_cast<std::uint32_t>(len);
    header_size_ = hdr;
    header_offset_ = pos;
    data_offset_ = static_cast<std::uint32_t>(offset);
    parsed_fields_ = parsed;
    ready_ = true;
    if (parsed <= index) [[unlikely]] {
      return kFastLocalFieldFallback;
    }
    const Entry e = entries[index];
    return (static_cast<std::uint64_t>(e.offset) << 32U) |
           static_cast<std::uint64_t>(e.serial_type);
  }

  [[nodiscard]] std::uint64_t TryResumeLookupLocalField(const std::byte* base, std::size_t len,
                                                        std::size_t index,
                                                        bool allow_format4_ints) noexcept {
    if (!ready_ || len != payload_size_ || index >= prepared_count_) [[unlikely]] {
      return kFastLocalFieldFallback;
    }
    Entry* const entries =
        prepared_count_ <= kInlineFieldCapacity ? inline_fields_.data() : overflow_fields_.data();
    std::uint32_t pos = header_offset_;
    std::uint32_t parsed = parsed_fields_;
    std::uint64_t offset = data_offset_;
    if (parsed <= index && pos < header_size_) {
      const auto& size_lut = allow_format4_ints ? kFastSerialTypeSizeFmt4 : kFastSerialTypeSizeFmt1;
      const auto limit = static_cast<std::uint32_t>(prepared_count_);
      while (pos < header_size_ && parsed < limit) {
        std::uint32_t st = 0U;
        std::uint32_t sz = 0U;
        std::uint32_t next_pos = 0U;
        if (!TryDecodeFastSerialType(base, pos, header_size_, size_lut, st, sz, next_pos))
            [[unlikely]] {
          break;
        }
        entries[parsed] = Entry{.serial_type = st, .offset = static_cast<std::uint32_t>(offset)};
        offset += sz;
        pos = next_pos;
        ++parsed;
      }
      if (offset > len || (pos == header_size_ && offset != len) ||
          (parsed <= index && pos < header_size_)) [[unlikely]] {
        return kFastLocalFieldFallback;
      }
      header_offset_ = pos;
      data_offset_ = static_cast<std::uint32_t>(offset);
      parsed_fields_ = parsed;
    }
    if (parsed <= index) [[unlikely]] {
      return kFastLocalFieldFallback;
    }
    const Entry e = entries[index];
    return (static_cast<std::uint64_t>(e.offset) << 32U) |
           static_cast<std::uint64_t>(e.serial_type);
  }

  std::array<Entry, kInlineFieldCapacity> inline_fields_{};
  std::vector<Entry> overflow_fields_;
  std::size_t prepared_count_ = 0;
  std::uint32_t payload_size_ = 0;
  std::uint32_t header_size_ = 0;
  std::uint32_t header_offset_ = 0;
  std::uint32_t data_offset_ = 0;
  std::uint32_t parsed_fields_ = 0;
  bool ready_ = false;
};

[[nodiscard]] inline bool TryDecodeInlineRecordSerialType(
    const std::byte* base, std::size_t pos, std::size_t hdr,
    const std::array<std::uint8_t, 256>& size_lut, std::uint32_t& st_out, std::size_t& sz_out,
    std::size_t& next_pos_out) noexcept {
  const std::uint8_t b0 = std::to_integer<std::uint8_t>(base[pos]);
  const std::uint8_t sz0 = size_lut[b0];
  if ((sz0 & 0x80U) == 0U) [[likely]] {
    st_out = b0;
    sz_out = sz0;
    next_pos_out = pos + 1U;
    return true;
  }
  if (b0 > 0x80U && pos + 1U < hdr) {
    const std::uint8_t b1 = std::to_integer<std::uint8_t>(base[pos + 1U]);
    if (b1 < 0x80U) [[likely]] {
      const std::uint32_t st2 = (static_cast<std::uint32_t>(b0 & 0x7FU) << 7U) | b1;
      st_out = st2;
      sz_out = static_cast<std::size_t>((st2 - 12U) >> 1U);
      next_pos_out = pos + 2U;
      return true;
    }
  }
  return false;
}

[[nodiscard]] inline FastRecordScalar VerifyMissingInlineRecordField(
    const std::byte* base, std::size_t len, std::uint8_t hdr, bool allow_format4_ints) noexcept {
  const auto& size_lut = allow_format4_ints ? kFastSerialTypeSizeFmt4 : kFastSerialTypeSizeFmt1;
  std::size_t offset = hdr;
  std::size_t pos = 1U;
  while (pos < hdr) {
    std::uint32_t st = 0U;
    std::size_t sz = 0U;
    std::size_t next_pos = 0U;
    if (!TryDecodeInlineRecordSerialType(base, pos, hdr, size_lut, st, sz, next_pos)) {
      return {};
    }
    offset += sz;
    pos = next_pos;
  }
  if (offset != len) {
    return {};
  }
  return FastRecordScalar{.kind = FastRecordScalarKind::Missing};
}

[[nodiscard]] inline std::uint64_t TryLookupInlineRecordField(
    const std::byte* base, std::size_t len, std::size_t index,
    bool allow_format4_ints = true) noexcept {
  if (len < 2U || len > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
    return kFastLocalFieldFallback;
  }
  const std::uint8_t hdr = std::to_integer<std::uint8_t>(base[0]);
  if (hdr >= 0x80U || hdr < 2U || hdr > len || index >= static_cast<std::size_t>(hdr) - 1U)
      [[unlikely]] {
    return kFastLocalFieldFallback;
  }
  if (hdr == 3U) {
    const std::uint8_t st0 = std::to_integer<std::uint8_t>(base[1]);
    const std::uint8_t st1 = std::to_integer<std::uint8_t>(base[2]);
    if (static_cast<std::uint8_t>(st0 - 1U) <= 5U && static_cast<std::uint8_t>(st1 - 1U) <= 5U) {
      const std::size_t sz0 = RecordSmallSerialTypeByteSize(st0);
      const std::size_t sz1 = RecordSmallSerialTypeByteSize(st1);
      if (3U + sz0 + sz1 != len) {
        return kFastLocalFieldFallback;
      }
      const std::uint32_t st = index == 0U ? st0 : st1;
      const std::uint32_t off = index == 0U ? 3U : static_cast<std::uint32_t>(3U + sz0);
      return (static_cast<std::uint64_t>(off) << 32U) | st;
    }
  }
  const auto& size_lut = allow_format4_ints ? kFastSerialTypeSizeFmt4 : kFastSerialTypeSizeFmt1;
  std::size_t offset = hdr;
  std::size_t pos = 1U;
  for (std::size_t col = 0U; col < index; ++col) {
    if (pos >= hdr) [[unlikely]] {
      return kFastLocalFieldFallback;
    }
    std::uint32_t st = 0U;
    std::size_t sz = 0U;
    std::size_t next_pos = 0U;
    if (!TryDecodeInlineRecordSerialType(base, pos, hdr, size_lut, st, sz, next_pos)) [[unlikely]] {
      return kFastLocalFieldFallback;
    }
    offset += sz;
    pos = next_pos;
  }
  if (pos >= hdr) [[unlikely]] {
    return kFastLocalFieldFallback;
  }
  std::uint32_t target_st = 0U;
  std::size_t target_sz = 0U;
  std::size_t next_pos = 0U;
  if (!TryDecodeInlineRecordSerialType(base, pos, hdr, size_lut, target_st, target_sz, next_pos) ||
      offset > len || target_sz > len - offset || (next_pos == hdr && offset + target_sz != len))
      [[unlikely]] {
    return kFastLocalFieldFallback;
  }
  return (static_cast<std::uint64_t>(offset) << 32U) | target_st;
}

[[nodiscard]] inline FastRecordScalar TryReadInlineRecordField(
    ByteView encoded, std::size_t index, bool allow_format4_ints = true) noexcept {
  const std::byte* const base = encoded.data();
  const std::size_t len = encoded.size();
  if (len < 2U) [[unlikely]] {
    return {};
  }
  const std::uint8_t hdr = std::to_integer<std::uint8_t>(base[0]);
  if (hdr >= 0x80U || hdr < 2U || hdr > len) [[unlikely]] {
    return {};
  }
  if (hdr == 3U && index <= 1U) {
    const std::uint8_t st0 = std::to_integer<std::uint8_t>(base[1]);
    const std::uint8_t st1 = std::to_integer<std::uint8_t>(base[2]);
    if (static_cast<std::uint8_t>(st0 - 1U) <= 5U && static_cast<std::uint8_t>(st1 - 1U) <= 5U) {
      const std::size_t sz0 = RecordSmallSerialTypeByteSize(st0);
      const std::size_t sz1 = RecordSmallSerialTypeByteSize(st1);
      if (3U + sz0 + sz1 != len) {
        return {};
      }
      const std::uint8_t st = index == 0U ? st0 : st1;
      const std::byte* const p = base + (index == 0U ? 3U : 3U + sz0);
      return FastRecordScalar{
          .kind = FastRecordScalarKind::Integer,
          .integer_value = DecodeRecordSignedInt(p, st),
      };
    }
  }
  if (index >= static_cast<std::size_t>(hdr) - 1U) [[unlikely]] {
    return VerifyMissingInlineRecordField(base, len, hdr, allow_format4_ints);
  }
  const auto& size_lut = allow_format4_ints ? kFastSerialTypeSizeFmt4 : kFastSerialTypeSizeFmt1;
  std::size_t offset = hdr;
  std::size_t pos = 1U;
  for (std::size_t col = 0U; col < index; ++col) {
    if (pos >= hdr) [[unlikely]] {
      return offset == len ? FastRecordScalar{.kind = FastRecordScalarKind::Missing}
                           : FastRecordScalar{};
    }
    std::uint32_t st = 0U;
    std::size_t sz = 0U;
    std::size_t next_pos = 0U;
    if (!TryDecodeInlineRecordSerialType(base, pos, hdr, size_lut, st, sz, next_pos)) [[unlikely]] {
      return {};
    }
    offset += sz;
    pos = next_pos;
  }
  if (pos >= hdr) [[unlikely]] {
    return offset == len ? FastRecordScalar{.kind = FastRecordScalarKind::Missing}
                         : FastRecordScalar{};
  }
  std::uint32_t st = 0U;
  std::size_t sz = 0U;
  std::size_t next_pos = 0U;
  if (!TryDecodeInlineRecordSerialType(base, pos, hdr, size_lut, st, sz, next_pos) ||
      offset > len || sz > len - offset || (next_pos == hdr && offset + sz != len)) [[unlikely]] {
    return {};
  }
  if (st == 0U) {
    return FastRecordScalar{.kind = FastRecordScalarKind::Null};
  }
  if (st == 8U || st == 9U || st <= 6U) {
    return FastRecordScalar{
        .kind = FastRecordScalarKind::Integer,
        .integer_value = DecodeRecordSignedIntFast(ByteView{base + offset, len - offset},
                                                   static_cast<std::uint8_t>(st)),
    };
  }
  if (st == 7U) {
    const double dv = DecodeRecordReal(base + offset);
    if (dv != dv) {
      return FastRecordScalar{.kind = FastRecordScalarKind::Null};
    }
    return FastRecordScalar{.kind = FastRecordScalarKind::Real, .real_value = dv};
  }
  return FastRecordScalar{
      .kind = (st & 1U) != 0U ? FastRecordScalarKind::Text : FastRecordScalarKind::Blob,
      .bytes_value = ByteView{base + offset, sz},
  };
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
  if (!IsRecordIntSerialType(st0, allow_format4_ints) ||
      !IsRecordIntSerialType(st1, allow_format4_ints)) {
    return false;
  }
  const std::size_t sz0 = RecordSmallSerialTypeByteSize(st0);
  const std::size_t sz1 = RecordSmallSerialTypeByteSize(st1);
  if (3U + sz0 + sz1 != len) {
    return false;
  }
  first_out = DecodeRecordSignedInt(base + 3U, st0);
  second_out = DecodeRecordSignedInt(base + 3U + sz0, st1);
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

using IndexSortDirection = SortDirection;
using IndexNullPlacement = NullPlacement;

class IndexColumnOrder final {
 public:
  IndexColumnOrder() noexcept : IndexColumnOrder(BinaryCollation()) {}

  explicit IndexColumnOrder(const Collation& collation,
                            IndexSortDirection direction = IndexSortDirection::Ascending,
                            IndexNullPlacement null_placement = IndexNullPlacement::First) noexcept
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

  static constexpr std::uint16_t kFastCol0Ok = 1U << 0U;
  static constexpr std::uint16_t kFastCol0Desc = 1U << 1U;
  static constexpr std::uint16_t kFastCol0Binary = 1U << 2U;
  static constexpr std::uint16_t kFastCol1Ok = 1U << 3U;
  static constexpr std::uint16_t kFastCol1Desc = 1U << 4U;
  static constexpr std::uint16_t kFastCol2Ok = 1U << 5U;
  static constexpr std::uint16_t kFastCol2Desc = 1U << 6U;
  static constexpr std::uint16_t kFastAllBuiltinCollations = 1U << 7U;

  [[nodiscard]] std::span<const IndexColumnOrder> columns() const noexcept {
    return std::span<const IndexColumnOrder>{data_, column_count_};
  }
  [[nodiscard]] std::span<const IndexColumnOrder> all_columns() const noexcept {
    return std::span<const IndexColumnOrder>{data_, all_field_count_};
  }
  [[nodiscard]] std::size_t key_field_count() const noexcept { return key_field_count_; }
  [[nodiscard]] std::size_t all_field_count() const noexcept { return all_field_count_; }
  [[nodiscard]] std::uint16_t fast_key_flags() const noexcept { return fast_key_flags_; }

 private:
  [[nodiscard]] static std::uint16_t ComputeFastKeyFlags(const IndexColumnOrder* cols,
                                                         std::size_t count) noexcept {
    if (cols == nullptr || count == 0U) {
      return 0U;
    }
    const auto col_ok = [](const IndexColumnOrder& col) noexcept {
      const bool asc = col.direction() == IndexSortDirection::Ascending;
      const bool desc = col.direction() == IndexSortDirection::Descending;
      return (asc || desc) &&
             col.null_placement() == (desc ? IndexNullPlacement::Last : IndexNullPlacement::First);
    };
    const auto is_builtin_collation = [](const Collation& col) noexcept {
      return &col == &BinaryCollation() || &col == &NoCaseCollation() || &col == &RTrimCollation();
    };
    std::uint16_t flags = kFastAllBuiltinCollations;
    for (std::size_t i = 0U; i < count; ++i) {
      if (!is_builtin_collation(cols[i].collation())) {
        flags = 0U;
        break;
      }
    }
    if (col_ok(cols[0])) {
      flags |= kFastCol0Ok;
      if (cols[0].direction() == IndexSortDirection::Descending) {
        flags |= kFastCol0Desc;
      }
      if (&cols[0].collation() == &BinaryCollation()) {
        flags |= kFastCol0Binary;
      }
    }
    if (count >= 2U && col_ok(cols[1])) {
      flags |= kFastCol1Ok;
      if (cols[1].direction() == IndexSortDirection::Descending) {
        flags |= kFastCol1Desc;
      }
    }
    if (count >= 3U && col_ok(cols[2])) {
      flags |= kFastCol2Ok;
      if (cols[2].direction() == IndexSortDirection::Descending) {
        flags |= kFastCol2Desc;
      }
    }
    return flags;
  }

  IndexComparisonInfo(std::shared_ptr<const IndexColumnOrder[]> columns, std::size_t column_count,
                      IndexKeyShape shape) noexcept
      : data_(columns.get()),
        columns_(std::move(columns)),
        column_count_(column_count),
        key_field_count_(static_cast<std::uint16_t>(shape.key_field_count)),
        all_field_count_(static_cast<std::uint16_t>(shape.all_field_count)),
        fast_key_flags_(ComputeFastKeyFlags(data_, column_count)) {}

  IndexComparisonInfo(const IndexColumnOrder* static_columns, std::size_t column_count,
                      IndexKeyShape shape) noexcept
      : data_(static_columns),
        column_count_(column_count),
        key_field_count_(static_cast<std::uint16_t>(shape.key_field_count)),
        all_field_count_(static_cast<std::uint16_t>(shape.all_field_count)),
        fast_key_flags_(ComputeFastKeyFlags(data_, column_count)) {}

  const IndexColumnOrder* data_ = nullptr;
  std::shared_ptr<const IndexColumnOrder[]> columns_{};
  std::size_t column_count_ = 0U;
  std::uint16_t key_field_count_ = 0U;
  std::uint16_t all_field_count_ = 0U;
  std::uint16_t fast_key_flags_ = 0U;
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
  Less,
  Equivalent,
  Greater,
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
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::Equivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareIndexRecord(
    const RecordPrefixView& record, std::span<const SqlValue> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::Equivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareIndexRecord(
    const RecordView& record, std::span<const RecordFieldView> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::Equivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareIndexRecord(
    const RecordPrefixView& record, std::span<const RecordFieldView> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::Equivalent);

[[nodiscard]] Result<IndexKeyComparison> CompareEncodedIndexRecord(
    ByteView encoded, std::span<const SqlValue> search_key,
    std::span<const IndexColumnOrder> columns,
    EqualPrefixResult equal_prefix_result = EqualPrefixResult::Equivalent,
    RecordCodecOptions options = {});

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_FORMAT_RECORD_CODEC_HPP_
