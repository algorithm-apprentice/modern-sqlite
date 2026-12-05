#ifndef MODERN_SQLITE_RUNTIME_SQL_VALUE_ACCESS_HPP_
#define MODERN_SQLITE_RUNTIME_SQL_VALUE_ACCESS_HPP_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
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

  static constexpr std::size_t kOwnedStorageBytes = sizeof(SqlValue::ByteStorage);
  static constexpr ByteCount kSharedColumnTerminatorBytes{3};

  [[nodiscard]] static std::int64_t Integer(const SqlValue& value) noexcept {
    const auto* result = std::get_if<std::int64_t>(&value.value_);
    if (result == nullptr) {
      std::terminate();
    }
    return *result;
  }
  [[nodiscard]] static double Real(const SqlValue& value) noexcept {
    const auto* result = std::get_if<double>(&value.value_);
    if (result == nullptr) {
      std::terminate();
    }
    return *result;
  }
  [[nodiscard]] static Utf8View Text(const SqlValue& value) noexcept {
    const auto result = value.text_value();
    if (!result.has_value()) {
      std::terminate();
    }
    return *result;
  }
  [[nodiscard]] static ByteView Blob(const SqlValue& value) noexcept {
    const auto result = value.blob_value();
    if (!result.has_value()) {
      std::terminate();
    }
    return *result;
  }
  [[nodiscard]] static double RealNumber(const SqlValue& value) noexcept;
  // Borrows the input or conversion scratch until either is changed or destroyed.
  [[nodiscard]] static const SqlValue& NumericOperand(const SqlValue& value,
                                                      std::optional<SqlValue>& scratch,
                                                      NumericOperandPolicy policy) {
    const SqlValueType type = value.type();
    if (type == SqlValueType::kNull || type == SqlValueType::kInteger ||
        type == SqlValueType::kReal) {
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
    value.value_ = std::monostate{};
    if (!std::holds_alternative<std::monostate>(value.storage_) &&
        !std::holds_alternative<SqlValue::RetainedBytes>(value.storage_)) {
      value.storage_ = std::monostate{};
    }
  }
  static void SetInteger(SqlValue& value, std::int64_t integer) noexcept {
    if (!std::holds_alternative<std::monostate>(value.storage_) &&
        !std::holds_alternative<SqlValue::RetainedBytes>(value.storage_)) {
      value.storage_ = std::monostate{};
    }
    value.value_ = integer;
  }
  static void SetReal(SqlValue& value, double real) noexcept {
    if (!std::holds_alternative<std::monostate>(value.storage_) &&
        !std::holds_alternative<SqlValue::RetainedBytes>(value.storage_)) {
      value.storage_ = std::monostate{};
    }
    if (!std::isnan(real)) {
      value.value_ = real;
    } else {
      value.value_ = std::monostate{};
    }
  }
  static void Release(SqlValue& value) noexcept {
    value.value_ = std::monostate{};
    value.storage_ = std::monostate{};
  }
  static void ClearForReuse(SqlValue& value, std::size_t max_retained_bytes = 256U) noexcept {
    value.value_ = std::monostate{};
    if (const auto* retained = std::get_if<SqlValue::RetainedBytes>(&value.storage_);
        retained != nullptr && retained->buffer.size().value() <= max_retained_bytes) {
      return;
    }
    if (!std::holds_alternative<std::monostate>(value.storage_)) {
      value.storage_ = std::monostate{};
    }
  }
  [[nodiscard]] static Status CopyText(SqlValue& value, Utf8View source) noexcept;
  [[nodiscard]] static Status CopyBlob(SqlValue& value, ByteView source) noexcept;
  [[nodiscard]] static Status Copy(SqlValue& destination, const SqlValue& source) noexcept;
  [[nodiscard]] static bool IsStaticBorrow(const SqlValue& value) noexcept {
    return std::holds_alternative<SqlValue::BorrowedText>(value.value_) ||
           std::holds_alternative<SqlValue::BorrowedJsonText>(value.value_) ||
           std::holds_alternative<SqlValue::BorrowedBlob>(value.value_);
  }
  [[nodiscard]] static Result<MutableByteView> PrepareBytes(SqlValue& value,
                                                            ByteCount size) noexcept;
  static void CommitBytes(SqlValue& value, ByteCount size, SqlValueType type) noexcept;
  static void ShareColumnBytes(SqlValue& value, std::shared_ptr<const ByteBuffer> storage,
                               ByteCount size, SqlValueType type) noexcept;

  // The source's byte owner must remain immutable and stable until the borrow ends.
  static void BorrowStable(SqlValue& destination, const SqlValue& source) noexcept {
    if (&destination == &source) {
      return;
    }
    switch (source.type()) {
      case SqlValueType::kNull:
        SetNull(destination);
        return;
      case SqlValueType::kInteger:
        SetInteger(destination, Integer(source));
        return;
      case SqlValueType::kReal:
        SetReal(destination, Real(source));
        return;
      case SqlValueType::kText: {
        const Utf8View text = Text(source);
        const std::uint8_t st = source.subtype();
        SetNull(destination);
        if (st == kJsonSqlValueSubtype) {
          destination.value_ = SqlValue::BorrowedJsonText{.view = text};
        } else {
          destination.value_ = SqlValue::BorrowedText{.view = text};
        }
        return;
      }
      case SqlValueType::kBlob: {
        BorrowStableBlob(destination, Blob(source));
        return;
      }
    }
    std::terminate();
  }
  static void BorrowStable(SqlValue& destination, SqlValue&& source) = delete;
  static void BorrowStable(SqlValue& destination, const SqlValue&& source) = delete;
  // An independent owner must keep the source bytes immutable until the borrow ends.
  static void BorrowStableBlob(SqlValue& destination, ByteView source) noexcept {
    SetNull(destination);
    destination.value_ = SqlValue::BorrowedBlob{.view = source};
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
          Error::Create(ErrorCode::kMisuse, "retained byte source has the wrong size"));
    }
    if (trailing_zeros.value() > std::numeric_limits<std::size_t>::max() - size.value()) {
      return std::unexpected(
          Error::Create(ErrorCode::kTooLarge, "retained byte length exceeds the size limit"));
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
          Error::Create(ErrorCode::kInternal, "retained byte storage is too small"));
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
