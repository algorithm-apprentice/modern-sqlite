#ifndef MODERN_SQLITE_RUNTIME_SQL_VALUE_ACCESS_HPP_
#define MODERN_SQLITE_RUNTIME_SQL_VALUE_ACCESS_HPP_

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {

class SqlValueAccess {
 public:
  enum class NumericOperandPolicy : std::uint8_t {
    Arithmetic,
    Function,
  };

  static constexpr std::size_t kOwnedStorageBytes = sizeof(SqlValue::StorageUnion);
  static constexpr ByteCount kSharedColumnTerminatorBytes{3};

  [[nodiscard]] static std::int64_t Integer(const SqlValue& value) noexcept {
    if (value.type_ != SqlValueType::Integer) {
      std::terminate();
    }
    return value.storage_.scalar.data.integer;
  }
  [[nodiscard]] static double Real(const SqlValue& value) noexcept {
    if (value.type_ != SqlValueType::Real) {
      std::terminate();
    }
    return value.storage_.scalar.data.real;
  }
  [[nodiscard]] static Utf8View Text(const SqlValue& value) noexcept {
    if (value.type_ != SqlValueType::Text) {
      std::terminate();
    }
    return Utf8View{std::string_view{value.text_data(), value.size_}};
  }
  [[nodiscard]] static ByteView Blob(const SqlValue& value) noexcept {
    if (value.type_ != SqlValueType::Blob) {
      std::terminate();
    }
    return ByteView{value.blob_data(), value.size_};
  }
  [[nodiscard]] static double RealNumber(const SqlValue& value) noexcept;
  // Borrows the input or conversion scratch until either is changed or destroyed.
  [[nodiscard]] static const SqlValue& NumericOperand(const SqlValue& value,
                                                      std::optional<SqlValue>& scratch,
                                                      NumericOperandPolicy policy) {
    const SqlValueType type = value.type();
    if (type == SqlValueType::Null || type == SqlValueType::Integer || type == SqlValueType::Real) {
      return value;
    }
    auto converted = ConvertNumericOperand(value, policy);
    if (!converted.has_value()) {
      return value;
    }
    scratch.emplace(std::move(*converted));
    return *scratch;
  }
  static const SqlValue& NumericOperand(SqlValue&&, std::optional<SqlValue>&,
                                        NumericOperandPolicy) = delete;
  static const SqlValue& NumericOperand(const SqlValue&&, std::optional<SqlValue>&,
                                        NumericOperandPolicy) = delete;

  // Output may alias either input; all reads precede primitive publication.
  static void Subtract(SqlValue& output, const SqlValue& left, const SqlValue& right);

  static void SetNull(SqlValue& value) noexcept {
    if ((value.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
      value.ReleaseNonRetainedStorage();
    }
    value.type_ = SqlValueType::Null;
    value.flags_ = 0U;
    value.subtype_ = 0U;
  }
  static void SetInteger(SqlValue& value, std::int64_t integer) noexcept {
    if ((value.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
      value.ReleaseNonRetainedStorage();
    }
    value.storage_.scalar.data.integer = integer;
    value.type_ = SqlValueType::Integer;
    value.flags_ = 0U;
    value.subtype_ = 0U;
  }
  static void SetReal(SqlValue& value, double real) noexcept {
    if ((value.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
      value.ReleaseNonRetainedStorage();
    }
    value.flags_ = 0U;
    value.subtype_ = 0U;
    if (!std::isnan(real)) {
      value.storage_.scalar.data.real = real;
      value.type_ = SqlValueType::Real;
    } else {
      value.type_ = SqlValueType::Null;
    }
  }
  static void Release(SqlValue& value) noexcept {
    if (value.storage_kind_ == SqlValue::StorageKind::Inline) {
      std::destroy_at(&value.storage_.inline_bytes);
      std::construct_at(&value.storage_.scalar);
      value.storage_kind_ = SqlValue::StorageKind::None;
    } else if (value.storage_kind_ != SqlValue::StorageKind::None) {
      value.ReleaseAllStorage();
    }
    value.size_ = 0U;
    value.type_ = SqlValueType::Null;
    value.flags_ = 0U;
    value.subtype_ = 0U;
  }
  [[nodiscard]] static bool HasExternalStorage(const SqlValue& value) noexcept {
    return value.storage_kind_ != SqlValue::StorageKind::None &&
           value.storage_kind_ != SqlValue::StorageKind::Inline;
  }
  static void ClearForReuse(SqlValue& value, std::size_t max_retained_bytes = 256U) noexcept {
    value.size_ = 0U;
    value.type_ = SqlValueType::Null;
    value.flags_ = 0U;
    value.subtype_ = 0U;
    if (value.storage_kind_ == SqlValue::StorageKind::None) [[likely]] {
      return;
    }
    if (value.storage_kind_ == SqlValue::StorageKind::Inline) {
      std::destroy_at(&value.storage_.inline_bytes);
      std::construct_at(&value.storage_.scalar);
      value.storage_kind_ = SqlValue::StorageKind::None;
      return;
    }
    if (value.storage_kind_ == SqlValue::StorageKind::Retained &&
        value.storage_.scalar.owner.bytes.size().value() <= max_retained_bytes) {
      return;
    }
    value.ReleaseAllStorage();
  }
  static void CopyInlineSmallBytes(char* dst, const void* src_void, std::size_t len) noexcept {
    const auto* src = static_cast<const char*>(src_void);
    if (len == 0U) {
      return;
    }
    if (len <= 3U) {
      const char b0 = src[0];
      const char b1 = src[len >> 1U];
      const char b2 = src[len - 1U];
      dst[0] = b0;
      dst[len >> 1U] = b1;
      dst[len - 1U] = b2;
      return;
    }
    if (len <= 8U) {
      std::uint32_t lo = 0U;
      std::uint32_t hi = 0U;
      std::memcpy(&lo, src, 4U);
      std::memcpy(&hi, src + (len - 4U), 4U);
      std::memcpy(dst, &lo, 4U);
      std::memcpy(dst + (len - 4U), &hi, 4U);
      return;
    }
    if (len <= 16U) {
      std::uint64_t lo = 0U;
      std::uint64_t hi = 0U;
      std::memcpy(&lo, src, 8U);
      std::memcpy(&hi, src + (len - 8U), 8U);
      std::memcpy(dst, &lo, 8U);
      std::memcpy(dst + (len - 8U), &hi, 8U);
      return;
    }
    std::memmove(dst, src, len);
  }
  [[nodiscard]] static bool TryCopySmallText(SqlValue& value, std::string_view sv) noexcept {
    if (sv.size() <= SqlValue::kInlineCapacity &&
        (value.storage_kind_ == SqlValue::StorageKind::Inline ||
         value.storage_kind_ == SqlValue::StorageKind::None)) [[likely]] {
      const char* const ptr = sv.data();
      const std::size_t len = sv.size();
      if (value.storage_kind_ == SqlValue::StorageKind::Inline) {
        CopyInlineSmallBytes(value.storage_.inline_bytes.data(), ptr, len);
        value.storage_.inline_bytes[len] = '\0';
      } else {
        std::destroy_at(&value.storage_.scalar);
        std::construct_at(&value.storage_.inline_bytes);
        CopyInlineSmallBytes(value.storage_.inline_bytes.data(), ptr, len);
        value.storage_.inline_bytes[len] = '\0';
        value.storage_kind_ = SqlValue::StorageKind::Inline;
      }
      value.size_ = static_cast<std::uint32_t>(len);
      value.type_ = SqlValueType::Text;
      value.flags_ = SqlValue::kFlagNeedsRelease;
      value.subtype_ = 0U;
      return true;
    }
    return false;
  }
  [[nodiscard]] static bool TryCopySmallBlob(SqlValue& value, ByteView source) noexcept {
    if (source.size() <= SqlValue::kInlineCapacity &&
        (value.storage_kind_ == SqlValue::StorageKind::Inline ||
         value.storage_kind_ == SqlValue::StorageKind::None)) [[likely]] {
      const std::byte* const ptr = source.data();
      const std::size_t len = source.size();
      if (value.storage_kind_ == SqlValue::StorageKind::Inline) {
        CopyInlineSmallBytes(value.storage_.inline_bytes.data(), ptr, len);
        value.storage_.inline_bytes[len] = '\0';
      } else {
        std::destroy_at(&value.storage_.scalar);
        std::construct_at(&value.storage_.inline_bytes);
        CopyInlineSmallBytes(value.storage_.inline_bytes.data(), ptr, len);
        value.storage_.inline_bytes[len] = '\0';
        value.storage_kind_ = SqlValue::StorageKind::Inline;
      }
      value.size_ = static_cast<std::uint32_t>(len);
      value.type_ = SqlValueType::Blob;
      value.flags_ = SqlValue::kFlagNeedsRelease;
      value.subtype_ = 0U;
      return true;
    }
    return false;
  }
  [[nodiscard]] static Status CopyText(SqlValue& value, Utf8View source) noexcept {
    const std::string_view sv = source.bytes();
    if (TryCopySmallText(value, sv)) [[likely]] {
      return {};
    }
    return CopyByteValue(value, AsBytes(sv), SqlValueType::Text);
  }
  [[nodiscard]] static Status CopyBlob(SqlValue& value, ByteView source) noexcept {
    if (TryCopySmallBlob(value, source)) [[likely]] {
      return {};
    }
    return CopyByteValue(value, source, SqlValueType::Blob);
  }
  [[nodiscard]] static Status Copy(SqlValue& destination, const SqlValue& source) noexcept;
  [[nodiscard]] static bool IsStaticBorrow(const SqlValue& value) noexcept {
    return (value.flags_ & SqlValue::kFlagStaticBorrow) != 0U;
  }
  [[nodiscard]] static bool IsEphemeralBorrow(const SqlValue& value) noexcept {
    return (value.flags_ & SqlValue::kFlagEphemeralBorrow) != 0U;
  }
  // Ephemeral borrow valid strictly within the current cursor row / straight-line FastOp epoch.
  // Unlike kFlagStaticBorrow, SqlValueAccess::Copy() always deep-copies kFlagEphemeralBorrow.
  static void BorrowEphemeralText(SqlValue& destination, std::string_view source) noexcept {
    if (source.size() > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
      std::terminate();
    }
    if ((destination.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
      destination.ReleaseNonRetainedStorage();
    }
    destination.storage_.scalar.data.text = source.data();
    destination.size_ = static_cast<std::uint32_t>(source.size());
    destination.type_ = SqlValueType::Text;
    destination.flags_ = SqlValue::kFlagEphemeralBorrow;
    destination.subtype_ = 0U;
  }
  static void BorrowEphemeralBlob(SqlValue& destination, ByteView source) noexcept {
    if (source.size() > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
      std::terminate();
    }
    if ((destination.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
      destination.ReleaseNonRetainedStorage();
    }
    destination.storage_.scalar.data.blob = source.data();
    destination.size_ = static_cast<std::uint32_t>(source.size());
    destination.type_ = SqlValueType::Blob;
    destination.flags_ = SqlValue::kFlagEphemeralBorrow;
    destination.subtype_ = 0U;
  }
  [[nodiscard]] static Result<MutableByteView> PrepareBytes(SqlValue& value,
                                                            ByteCount size) noexcept;
  static void CommitBytes(SqlValue& value, ByteCount size, SqlValueType type) noexcept;
  static void ShareColumnBytes(SqlValue& value, SharedByteBuffer storage, ByteCount size,
                               SqlValueType type) noexcept;

  // The source's byte owner must remain immutable and stable until the borrow ends.
  static void BorrowStable(SqlValue& destination, const SqlValue& source) noexcept {
    assert(!IsEphemeralBorrow(source));
    if (&destination == &source) {
      return;
    }
    const std::uint8_t st = source.subtype_;
    switch (source.type_) {
      case SqlValueType::Null:
        if (source.storage_kind_ == SqlValue::StorageKind::Pointer &&
            source.storage_.pointer != nullptr) {
          Release(destination);
          std::destroy_at(&destination.storage_.scalar);
          std::construct_at(&destination.storage_.pointer, source.storage_.pointer);
          destination.storage_kind_ = SqlValue::StorageKind::Pointer;
          destination.flags_ = SqlValue::kFlagNeedsRelease;
        } else {
          SetNull(destination);
        }
        destination.subtype_ = st;
        return;
      case SqlValueType::Integer:
        SetInteger(destination, source.storage_.scalar.data.integer);
        destination.subtype_ = st;
        return;
      case SqlValueType::Real:
        SetReal(destination, source.storage_.scalar.data.real);
        destination.subtype_ = st;
        return;
      case SqlValueType::Text: {
        const char* const text_ptr = source.text_data();
        const std::uint32_t text_size = source.size_;
        if ((destination.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
          destination.ReleaseNonRetainedStorage();
        }
        destination.storage_.scalar.data.text = text_ptr;
        destination.size_ = text_size;
        destination.type_ = SqlValueType::Text;
        destination.flags_ = SqlValue::kFlagStaticBorrow;
        destination.subtype_ = st;
        return;
      }
      case SqlValueType::Blob: {
        const std::byte* const blob_ptr = source.blob_data();
        const std::uint32_t blob_size = source.size_;
        if ((destination.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
          destination.ReleaseNonRetainedStorage();
        }
        destination.storage_.scalar.data.blob = blob_ptr;
        destination.size_ = blob_size;
        destination.type_ = SqlValueType::Blob;
        destination.flags_ = SqlValue::kFlagStaticBorrow;
        destination.subtype_ = st;
        return;
      }
    }
    std::terminate();
  }
  static void BorrowStable(SqlValue& destination, SqlValue&& source) = delete;
  static void BorrowStable(SqlValue& destination, const SqlValue&& source) = delete;
  // An independent owner must keep the source bytes immutable until the borrow ends.
  static void BorrowStableBlob(SqlValue& destination, ByteView source) noexcept {
    if (source.size() > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
      std::terminate();
    }
    if ((destination.flags_ & SqlValue::kFlagNeedsRelease) != 0U) [[unlikely]] {
      destination.ReleaseNonRetainedStorage();
    }
    destination.storage_.scalar.data.blob = source.data();
    destination.size_ = static_cast<std::uint32_t>(source.size());
    destination.type_ = SqlValueType::Blob;
    destination.flags_ = SqlValue::kFlagStaticBorrow;
    destination.subtype_ = 0U;
  }

  [[nodiscard]] static Result<ByteView> RetainBytes(ByteBuffer& storage, ByteView source,
                                                    ByteCount trailing_zeros = {}) noexcept {
    auto retained = RetainStorage(storage, ByteCount{source.size()}, trailing_zeros, source);
    if (!retained.has_value()) {
      return std::unexpected(std::move(retained.error()));
    }
    return ByteView{*retained};
  }

 private:
  static constexpr ByteCount kTerminatorBytes{2};

  [[nodiscard]] static std::optional<SqlValue> ConvertNumericOperand(const SqlValue& value,
                                                                     NumericOperandPolicy policy);

  [[nodiscard]] static Result<MutableByteView> RetainStorage(
      ByteBuffer& storage, ByteCount size, ByteCount trailing_zeros,
      std::optional<ByteView> source) noexcept try {
    if (source.has_value() && source->size() != size.value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "retained byte source has the wrong size"));
    }
    if (trailing_zeros.value() > std::numeric_limits<std::size_t>::max() - size.value()) {
      return std::unexpected(
          Error::Create(ErrorCode::TooLarge, "retained byte length exceeds the size limit"));
    }
    const std::size_t required = size.value() + trailing_zeros.value();
    ByteBuffer grown;
    ByteBuffer* destination = &storage;
    if (storage.size().value() < required) {
      grown = ByteBuffer{ByteCount{required}};
      destination = &grown;
    }
    if (source.has_value() && !CopyBytes(destination->mutable_view(), *source).has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "retained byte storage is too small"));
    }
    std::ranges::fill(destination->mutable_view().subspan(size.value(), trailing_zeros.value()),
                      std::byte{});
    if (destination == &grown) {
      storage = std::move(grown);
    }
    return storage.mutable_view().first(size.value());
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] static Status CopyByteValue(SqlValue& value, ByteView source,
                                            SqlValueType type) noexcept;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_RUNTIME_SQL_VALUE_ACCESS_HPP_
