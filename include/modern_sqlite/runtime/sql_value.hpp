#ifndef MODERN_SQLITE_RUNTIME_SQL_VALUE_HPP_
#define MODERN_SQLITE_RUNTIME_SQL_VALUE_HPP_

#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

inline constexpr std::size_t kMaximumRecordFieldCount = 65'534;
inline constexpr std::uint8_t kJsonSqlValueSubtype = static_cast<std::uint8_t>('J');

enum class SqlValueType : std::uint8_t {
  kNull = 0,
  kInteger = 1,
  kReal = 2,
  kText = 3,
  kBlob = 4,
};

enum class TypeAffinity : std::uint8_t {
  kNone,
  kBlob,
  kText,
  kNumeric,
  kInteger,
  kReal,
};

enum class CastTarget : std::uint8_t {
  kInteger,
  kReal,
  kNumeric,
  kText,
  kBlob,
};

enum class SqlComparison : std::uint8_t {
  kEqual,
  kNotEqual,
  kLess,
  kLessEqual,
  kGreater,
  kGreaterEqual,
  kIs,
  kIsNot,
};

enum class SqlTruthValue : std::uint8_t {
  kFalse,
  kTrue,
  kNull,
};

class SqlValue {
 public:
  SqlValue() noexcept = default;

  SqlValue(const SqlValue&) = delete;
  SqlValue& operator=(const SqlValue&) = delete;
  SqlValue(SqlValue&& other) noexcept
      : data_(other.data_),
        size_(other.size_),
        type_(other.type_),
        flags_(other.flags_),
        storage_kind_(other.storage_kind_) {
    if (other.storage_kind_ != StorageKind::kNone) {
      MoveStorageFrom(other);
    } else {
      other.type_ = SqlValueType::kNull;
      other.flags_ = 0U;
    }
  }
  SqlValue& operator=(SqlValue&& other) noexcept {
    if (this != &other) {
      if (storage_kind_ != StorageKind::kNone) {
        DestroyStorage();
      }
      data_ = other.data_;
      size_ = other.size_;
      type_ = other.type_;
      flags_ = other.flags_;
      storage_kind_ = other.storage_kind_;
      if (other.storage_kind_ != StorageKind::kNone) {
        MoveStorageFrom(other);
      } else {
        other.type_ = SqlValueType::kNull;
        other.flags_ = 0U;
      }
    }
    return *this;
  }
  ~SqlValue() {
    if (storage_kind_ != StorageKind::kNone) {
      DestroyStorage();
    }
  }

  [[nodiscard]] static SqlValue Integer(std::int64_t value) noexcept {
    SqlValue result;
    result.data_.integer = value;
    result.type_ = SqlValueType::kInteger;
    return result;
  }
  [[nodiscard]] static SqlValue Real(double value) noexcept {
    SqlValue result;
    if (!std::isnan(value)) {
      result.data_.real = value;
      result.type_ = SqlValueType::kReal;
    }
    return result;
  }
  [[nodiscard]] static SqlValue Text(std::string value);
  [[nodiscard]] static SqlValue Blob(ByteBuffer value) noexcept;

  [[nodiscard]] SqlValue Clone() const;

  [[nodiscard]] SqlValueType type() const noexcept { return type_; }
  [[nodiscard]] std::optional<std::int64_t> integer_value() const noexcept {
    if (type_ == SqlValueType::kInteger) {
      return data_.integer;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<double> real_value() const noexcept {
    if (type_ == SqlValueType::kReal) {
      return data_.real;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<Utf8View> text_value() const noexcept {
    if (type_ == SqlValueType::kText) {
      if (size_ == 0U && data_.text == nullptr) {
        return Utf8View{};
      }
      return Utf8View{std::string_view{data_.text, size_}};
    }
    return std::nullopt;
  }
  [[nodiscard]] const char* nul_terminated_text_c_str() const noexcept {
    if (type_ != SqlValueType::kText) {
      return nullptr;
    }
    if (size_ == 0U) {
      return "";
    }
    if ((flags_ & kFlagStaticBorrow) == 0U &&
        (storage_kind_ == StorageKind::kString || storage_kind_ == StorageKind::kRetained ||
         storage_kind_ == StorageKind::kShared)) {
      return data_.text;
    }
    return nullptr;
  }
  [[nodiscard]] std::optional<ByteView> blob_value() const noexcept {
    if (type_ == SqlValueType::kBlob) {
      if (size_ == 0U && data_.blob == nullptr) {
        return ByteView{};
      }
      return ByteView{data_.blob, size_};
    }
    return std::nullopt;
  }
  [[nodiscard]] std::size_t owned_capacity_bytes() const noexcept;
  [[nodiscard]] std::uint8_t subtype() const noexcept {
    return (flags_ & kFlagJsonSubtype) != 0U ? kJsonSqlValueSubtype : 0U;
  }
  void set_subtype(std::uint8_t subtype) noexcept {
    if (type_ != SqlValueType::kText) {
      return;
    }
    if (subtype == kJsonSqlValueSubtype) {
      flags_ = static_cast<std::uint8_t>(flags_ | kFlagJsonSubtype);
    } else {
      flags_ = static_cast<std::uint8_t>(flags_ & ~kFlagJsonSubtype);
    }
  }

 private:
  friend class SqlValueAccess;

  static constexpr std::uint8_t kFlagStaticBorrow = 0x01U;
  static constexpr std::uint8_t kFlagJsonSubtype = 0x02U;
  static constexpr std::uint8_t kFlagNeedsRelease = 0x04U;

  enum class StorageKind : std::uint8_t {
    kNone = 0,
    kString = 1,
    kByteBuffer = 2,
    kRetained = 3,
    kShared = 4,
  };

  union Payload {
    std::int64_t integer;
    double real;
    const char* text;
    const std::byte* blob;
  };

  union StorageUnion {
    constexpr StorageUnion() noexcept : empty{} {}
    ~StorageUnion() {}
    StorageUnion(const StorageUnion&) = delete;
    StorageUnion& operator=(const StorageUnion&) = delete;

    std::monostate empty;
    std::string text;
    ByteBuffer bytes;
    std::shared_ptr<const ByteBuffer> shared;
  };

  void DestroyStorage() noexcept;
  void ReleaseNonRetainedStorage() noexcept;
  void MoveStorageFrom(SqlValue& other) noexcept;

  Payload data_{.integer = 0};
  std::size_t size_ = 0;
  SqlValueType type_ = SqlValueType::kNull;
  std::uint8_t flags_ = 0;
  StorageKind storage_kind_ = StorageKind::kNone;
  StorageUnion storage_{};
};

[[nodiscard]] SqlValue ApplyAffinity(SqlValue value, TypeAffinity affinity);
[[nodiscard]] SqlValue ApplyNumericType(SqlValue value);
[[nodiscard]] SqlValue CastValue(SqlValue value, CastTarget target);
[[nodiscard]] SqlValue CoerceNumericForArithmetic(const SqlValue& value);
[[nodiscard]] std::int64_t CoerceIntegerForBitwise(const SqlValue& value) noexcept;
// Component of SQLite's non-cryptographic, BINARY-only transient membership filter.
[[nodiscard]] std::uint64_t HashSqlValueForMembership(const SqlValue& value) noexcept;
[[nodiscard]] SqlTruthValue EvaluateSqlTruth(const SqlValue& value) noexcept;

[[nodiscard]] std::strong_ordering CompareSqlIntegers(std::int64_t left,
                                                      std::int64_t right) noexcept;
[[nodiscard]] std::strong_ordering CompareSqlIntegerAndReal(std::int64_t left,
                                                            double right) noexcept;
[[nodiscard]] std::strong_ordering CompareSqlRealAndInteger(double left,
                                                            std::int64_t right) noexcept;
[[nodiscard]] std::strong_ordering CompareSqlReals(double left, double right) noexcept;
[[nodiscard]] std::strong_ordering CompareSqlValues(const SqlValue& left,
                                                    const SqlValue& right) noexcept;
[[nodiscard]] SqlTruthValue EvaluateSqlComparison(const SqlValue& left, const SqlValue& right,
                                                  SqlComparison comparison) noexcept;

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_RUNTIME_SQL_VALUE_HPP_
