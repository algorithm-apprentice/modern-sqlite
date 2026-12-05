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
  SqlValue(SqlValue&& other) noexcept;
  SqlValue& operator=(SqlValue&& other) noexcept;
  ~SqlValue() = default;

  [[nodiscard]] static SqlValue Integer(std::int64_t value) noexcept {
    SqlValue result;
    result.value_ = value;
    return result;
  }
  [[nodiscard]] static SqlValue Real(double value) noexcept {
    SqlValue result;
    if (!std::isnan(value)) {
      result.value_ = value;
    }
    return result;
  }
  [[nodiscard]] static SqlValue Text(std::string value);
  [[nodiscard]] static SqlValue Blob(ByteBuffer value) noexcept;

  [[nodiscard]] SqlValue Clone() const;

  [[nodiscard]] SqlValueType type() const noexcept {
    static constexpr std::array kLogicalTypes{
        SqlValueType::kNull, SqlValueType::kInteger, SqlValueType::kReal,
        SqlValueType::kText, SqlValueType::kBlob,    SqlValueType::kText,
        SqlValueType::kBlob, SqlValueType::kText,    SqlValueType::kText,
    };
    static_assert(kLogicalTypes.size() == std::variant_size_v<LogicalValue>);
    return kLogicalTypes[value_.index()];
  }
  [[nodiscard]] std::optional<std::int64_t> integer_value() const noexcept {
    if (const auto* value = std::get_if<std::int64_t>(&value_); value != nullptr) {
      return *value;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<double> real_value() const noexcept {
    if (const auto* value = std::get_if<double>(&value_); value != nullptr) {
      return *value;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<Utf8View> text_value() const noexcept {
    if (const auto* value = std::get_if<Utf8View>(&value_); value != nullptr) {
      return *value;
    }
    if (const auto* value = std::get_if<BorrowedText>(&value_); value != nullptr) {
      return value->view;
    }
    if (const auto* value = std::get_if<JsonText>(&value_); value != nullptr) {
      return value->view;
    }
    if (const auto* value = std::get_if<BorrowedJsonText>(&value_); value != nullptr) {
      return value->view;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::optional<ByteView> blob_value() const noexcept {
    if (const auto* value = std::get_if<ByteView>(&value_); value != nullptr) {
      return *value;
    }
    if (const auto* value = std::get_if<BorrowedBlob>(&value_); value != nullptr) {
      return value->view;
    }
    return std::nullopt;
  }
  [[nodiscard]] std::size_t owned_capacity_bytes() const noexcept;
  [[nodiscard]] std::uint8_t subtype() const noexcept {
    if (std::holds_alternative<JsonText>(value_) ||
        std::holds_alternative<BorrowedJsonText>(value_)) {
      return kJsonSqlValueSubtype;
    }
    return 0U;
  }
  void set_subtype(std::uint8_t subtype) noexcept;

 private:
  friend class SqlValueAccess;

  struct RetainedBytes {
    ByteBuffer buffer;
  };
  struct BorrowedText {
    Utf8View view;
  };
  struct BorrowedBlob {
    ByteView view;
  };
  struct JsonText {
    Utf8View view;
  };
  struct BorrowedJsonText {
    Utf8View view;
  };
  struct SharedBytes {
    std::shared_ptr<const ByteBuffer> buffer;
  };

  using ByteStorage =
      std::variant<std::monostate, std::string, ByteBuffer, RetainedBytes, SharedBytes>;
  using LogicalValue = std::variant<std::monostate, std::int64_t, double, Utf8View, ByteView,
                                    BorrowedText, BorrowedBlob, JsonText, BorrowedJsonText>;

  void RebindOwnedText() noexcept;

  ByteStorage storage_;
  LogicalValue value_;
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
