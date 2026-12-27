#ifndef MODERN_SQLITE_RUNTIME_SQL_VALUE_HPP_
#define MODERN_SQLITE_RUNTIME_SQL_VALUE_HPP_

#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

inline constexpr std::size_t kMaximumRecordFieldCount = 65'534;
inline constexpr std::uint8_t kJsonSqlValueSubtype = static_cast<std::uint8_t>('J');

enum class SqlValueType : std::uint8_t {
  Null = 0,
  Integer = 1,
  Real = 2,
  Text = 3,
  Blob = 4,
};

enum class TypeAffinity : std::uint8_t {
  None,
  Blob,
  Text,
  Numeric,
  Integer,
  Real,
};

[[nodiscard]] constexpr bool IsNumericAffinity(TypeAffinity affinity) noexcept {
  return affinity == TypeAffinity::Numeric || affinity == TypeAffinity::Integer ||
         affinity == TypeAffinity::Real;
}

enum class CastTarget : std::uint8_t {
  Integer,
  Real,
  Numeric,
  Text,
  Blob,
};

enum class SqlComparison : std::uint8_t {
  Equal,
  NotEqual,
  Less,
  LessEqual,
  Greater,
  GreaterEqual,
  Is,
  IsNot,
};

enum class SqlTruthValue : std::uint8_t {
  False,
  True,
  Null,
};

enum class SortDirection : std::uint8_t {
  Ascending,
  Descending,
};

enum class NullPlacement : std::uint8_t {
  First,
  Last,
};

enum class AggregateExtremumKind : std::uint8_t {
  None,
  Minimum,
  Maximum,
};

class SqlValue {
 public:
  SqlValue() noexcept = default;

  SqlValue(const SqlValue&) = delete;
  SqlValue& operator=(const SqlValue&) = delete;
  SqlValue(SqlValue&& other) noexcept
      : size_(other.size_),
        type_(other.type_),
        flags_(other.flags_),
        storage_kind_(other.storage_kind_),
        subtype_(other.subtype_) {
    if (other.storage_kind_ == StorageKind::None) {
      storage_.scalar.data = other.storage_.scalar.data;
      other.size_ = 0U;
      other.type_ = SqlValueType::Null;
      other.flags_ = 0U;
      other.subtype_ = 0U;
    } else if (other.storage_kind_ == StorageKind::Inline) {
      std::destroy_at(&storage_.scalar);
      std::construct_at(&storage_.inline_bytes, other.storage_.inline_bytes);
      std::destroy_at(&other.storage_.inline_bytes);
      std::construct_at(&other.storage_.scalar);
      other.size_ = 0U;
      other.type_ = SqlValueType::Null;
      other.flags_ = 0U;
      other.storage_kind_ = StorageKind::None;
      other.subtype_ = 0U;
    } else {
      MoveStorageFrom(other);
    }
  }
  SqlValue& operator=(SqlValue&& other) noexcept {
    if (this != &other) {
      if (storage_kind_ != StorageKind::None) {
        ReleaseAllStorage();
      }
      size_ = other.size_;
      type_ = other.type_;
      flags_ = other.flags_;
      storage_kind_ = other.storage_kind_;
      subtype_ = other.subtype_;
      if (other.storage_kind_ == StorageKind::None) {
        storage_.scalar.data = other.storage_.scalar.data;
        other.size_ = 0U;
        other.type_ = SqlValueType::Null;
        other.flags_ = 0U;
        other.subtype_ = 0U;
      } else if (other.storage_kind_ == StorageKind::Inline) {
        std::destroy_at(&storage_.scalar);
        std::construct_at(&storage_.inline_bytes, other.storage_.inline_bytes);
        std::destroy_at(&other.storage_.inline_bytes);
        std::construct_at(&other.storage_.scalar);
        other.size_ = 0U;
        other.type_ = SqlValueType::Null;
        other.flags_ = 0U;
        other.storage_kind_ = StorageKind::None;
        other.subtype_ = 0U;
      } else {
        MoveStorageFrom(other);
      }
    }
    return *this;
  }
  ~SqlValue() {
    if (storage_kind_ > StorageKind::Inline) {
      DestroyStorage();
    }
  }

  [[nodiscard]] static SqlValue Integer(std::int64_t value) noexcept {
    SqlValue result;
    result.storage_.scalar.data.integer = value;
    result.type_ = SqlValueType::Integer;
    return result;
  }
  [[nodiscard]] static SqlValue Real(double value) noexcept {
    SqlValue result;
    if (!std::isnan(value)) {
      result.storage_.scalar.data.real = value;
      result.type_ = SqlValueType::Real;
    }
    return result;
  }
  [[nodiscard]] static SqlValue Text(std::string value);
  [[nodiscard]] static SqlValue Text(Utf8View value);
  [[nodiscard]] static SqlValue Blob(ByteBuffer value) noexcept;
  [[nodiscard]] static SqlValue Pointer(void* ptr, const char* type_name,
                                        void (*destructor)(void*));

  [[nodiscard]] SqlValue Clone() const;

  [[nodiscard]] SqlValueType type() const noexcept { return type_; }
  [[nodiscard]] bool has_pointer() const noexcept { return storage_kind_ == StorageKind::Pointer; }
  [[nodiscard]] void* pointer_value(const char* type_name) const noexcept;
  [[nodiscard]] std::optional<std::int64_t> integer_value() const noexcept {
    if (type_ == SqlValueType::Integer) {
      return storage_.scalar.data.integer;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<double> real_value() const noexcept {
    if (type_ == SqlValueType::Real) {
      return storage_.scalar.data.real;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<Utf8View> text_value() const noexcept {
    if (type_ == SqlValueType::Text) {
      const char* const ptr = text_data();
      if (size_ == 0U && ptr == nullptr) {
        return Utf8View{};
      }
      return Utf8View{std::string_view{ptr, size_}};
    }
    return std::nullopt;
  }
  [[nodiscard]] const char* nul_terminated_text_c_str() const noexcept {
    if (type_ != SqlValueType::Text) {
      return nullptr;
    }
    if (size_ == 0U) {
      return "";
    }
    if ((flags_ & (kFlagStaticBorrow | kFlagEphemeralBorrow)) == 0U) {
      if (storage_kind_ == StorageKind::Inline) {
        return storage_.inline_bytes.data();
      }
      if (storage_kind_ == StorageKind::Retained || storage_kind_ == StorageKind::ByteBuffer ||
          storage_kind_ == StorageKind::Shared) {
        return storage_.scalar.data.text;
      }
    }
    return nullptr;
  }
  [[nodiscard]] std::optional<ByteView> blob_value() const noexcept {
    if (type_ == SqlValueType::Blob) {
      const std::byte* const ptr = blob_data();
      if (size_ == 0U && ptr == nullptr) {
        return ByteView{};
      }
      return ByteView{ptr, size_};
    }
    return std::nullopt;
  }
  [[nodiscard]] std::size_t owned_capacity_bytes() const noexcept;
  [[nodiscard]] std::uint8_t subtype() const noexcept { return subtype_; }
  void set_subtype(std::uint8_t subtype) noexcept { subtype_ = subtype; }

 private:
  friend class SqlValueAccess;

  static constexpr std::uint8_t kFlagStaticBorrow = 0x01U;
  static constexpr std::uint8_t kFlagEphemeralBorrow = 0x02U;
  static constexpr std::uint8_t kFlagNeedsRelease = 0x04U;
  static constexpr std::size_t kInlineCapacity = 15U;

  enum class StorageKind : std::uint8_t {
    None = 0,
    Inline = 1,
    Retained = 2,
    ByteBuffer = 3,
    Shared = 4,
    Pointer = 5,
  };

  struct PointerPayload final {
    void* ptr = nullptr;
    const char* type_name = nullptr;
    void (*destructor)(void*) = nullptr;

    ~PointerPayload() {
      if (destructor != nullptr && ptr != nullptr) {
        destructor(ptr);
      }
    }
  };

  union Payload {
    std::int64_t integer;
    double real;
    const char* text;
    const std::byte* blob;
  };

  union Owner8 {
    constexpr Owner8() noexcept : bytes{} {}
    ~Owner8() {}
    Owner8(const Owner8&) = delete;
    Owner8& operator=(const Owner8&) = delete;

    ByteBuffer bytes;
    SharedByteBuffer shared;
  };

  struct ScalarOrOwned {
    Payload data{.integer = 0};
    Owner8 owner{};
  };

  union StorageUnion {
    constexpr StorageUnion() noexcept : scalar{} {}
    ~StorageUnion() {}
    StorageUnion(const StorageUnion&) = delete;
    StorageUnion& operator=(const StorageUnion&) = delete;

    ScalarOrOwned scalar;
    std::array<char, kInlineCapacity + 1U> inline_bytes;
    std::shared_ptr<const PointerPayload> pointer;
  };

  [[nodiscard]] const char* text_data() const noexcept {
    return storage_kind_ == StorageKind::Inline ? storage_.inline_bytes.data()
                                                : storage_.scalar.data.text;
  }

  [[nodiscard]] const std::byte* blob_data() const noexcept {
    return storage_kind_ == StorageKind::Inline
               ? std::as_bytes(std::span<const char>{storage_.inline_bytes}).data()
               : storage_.scalar.data.blob;
  }

  void DestroyStorage() noexcept;
  void ReleaseNonRetainedStorage() noexcept;
  void ReleaseAllStorage() noexcept;
  void MoveStorageFrom(SqlValue& other) noexcept;

  StorageUnion storage_{};
  std::uint32_t size_ = 0;
  SqlValueType type_ = SqlValueType::Null;
  std::uint8_t flags_ = 0;
  StorageKind storage_kind_ = StorageKind::None;
  std::uint8_t subtype_ = 0;
};

static_assert(sizeof(SqlValue) == 24U);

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
[[nodiscard]] constexpr bool EvaluateSqlOrderingBool(std::weak_ordering ordering,
                                                     SqlComparison comparison) noexcept {
  switch (comparison) {
    case SqlComparison::Equal:
    case SqlComparison::Is:
      return ordering == std::weak_ordering::equivalent;
    case SqlComparison::NotEqual:
    case SqlComparison::IsNot:
      return ordering != std::weak_ordering::equivalent;
    case SqlComparison::Less:
      return ordering == std::weak_ordering::less;
    case SqlComparison::LessEqual:
      return ordering != std::weak_ordering::greater;
    case SqlComparison::Greater:
      return ordering == std::weak_ordering::greater;
    case SqlComparison::GreaterEqual:
      return ordering != std::weak_ordering::less;
  }
  return false;
}

[[nodiscard]] constexpr SqlTruthValue EvaluateSqlOrdering(std::weak_ordering ordering,
                                                          SqlComparison comparison) noexcept {
  return EvaluateSqlOrderingBool(ordering, comparison) ? SqlTruthValue::True : SqlTruthValue::False;
}

[[nodiscard]] SqlTruthValue EvaluateSqlComparison(const SqlValue& left, const SqlValue& right,
                                                  SqlComparison comparison) noexcept;

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_RUNTIME_SQL_VALUE_HPP_
