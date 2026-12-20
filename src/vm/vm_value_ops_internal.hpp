#ifndef MODERN_SQLITE_SRC_VM_VM_VALUE_OPS_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_VM_VM_VALUE_OPS_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/bytecode/instructions.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/vm/vm.hpp"

namespace modern_sqlite::vm_detail {

template <typename T, std::size_t InlineCap>
class FixedSmallArray final {
  static_assert(InlineCap > 0U, "FixedSmallArray requires a positive inline capacity");

  using RawArray = T[InlineCap];  // NOLINT(modernize-avoid-c-arrays)

 public:
  using value_type = T;
  using iterator = T*;
  using const_iterator = const T*;

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  FixedSmallArray() noexcept : data_(InlineData()) {}
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  explicit FixedSmallArray(std::size_t count) {
    if (count > InlineCap) {
      heap_.resize(count);
      data_ = heap_.data();
      size_ = count;
    } else {
      data_ = InlineData();
      try {
        while (size_ < count) {
          std::construct_at(data_ + size_);
          ++size_;
        }
      } catch (...) {
        DestroyInline();
        throw;
      }
    }
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  FixedSmallArray(std::size_t count, const T& value) {
    if (count > InlineCap) {
      heap_.assign(count, value);
      data_ = heap_.data();
      size_ = count;
    } else {
      data_ = InlineData();
      try {
        while (size_ < count) {
          std::construct_at(data_ + size_, value);
          ++size_;
        }
      } catch (...) {
        DestroyInline();
        throw;
      }
    }
  }
  FixedSmallArray(const FixedSmallArray&) = delete;
  FixedSmallArray& operator=(const FixedSmallArray&) = delete;
  FixedSmallArray(FixedSmallArray&&) = delete;
  FixedSmallArray& operator=(FixedSmallArray&&) = delete;
  ~FixedSmallArray() {
    if (heap_.empty() && size_ != 0U) {
      DestroyInline();
    }
  }

  [[nodiscard]] T* data() noexcept { return data_; }
  [[nodiscard]] const T* data() const noexcept { return data_; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }
  [[nodiscard]] T& operator[](std::size_t index) noexcept { return data_[index]; }
  [[nodiscard]] const T& operator[](std::size_t index) const noexcept { return data_[index]; }
  [[nodiscard]] T* begin() noexcept { return data_; }
  [[nodiscard]] T* end() noexcept { return data_ + size_; }
  [[nodiscard]] const T* begin() const noexcept { return data_; }
  [[nodiscard]] const T* end() const noexcept { return data_ + size_; }

  void ResetDefault(std::size_t count) {
    if (heap_.empty()) {
      DestroyInline();
    } else {
      heap_.clear();
      data_ = InlineData();
      size_ = 0U;
    }
    if (count > InlineCap) {
      heap_.resize(count);
      data_ = heap_.data();
      size_ = count;
    } else {
      data_ = InlineData();
      try {
        while (size_ < count) {
          std::construct_at(data_ + size_);
          ++size_;
        }
      } catch (...) {
        DestroyInline();
        throw;
      }
    }
  }

  void ResetValue(std::size_t count, const T& value) {
    if (count <= InlineCap && heap_.empty()) {
      if (count <= size_) {
        std::fill_n(data_, count, value);
        while (size_ > count) {
          --size_;
          std::destroy_at(data_ + size_);
        }
      } else {
        std::fill_n(data_, size_, value);
        try {
          while (size_ < count) {
            std::construct_at(data_ + size_, value);
            ++size_;
          }
        } catch (...) {
          DestroyInline();
          throw;
        }
      }
      return;
    }
    if (heap_.empty()) {
      DestroyInline();
    } else {
      heap_.clear();
      data_ = InlineData();
      size_ = 0U;
    }
    if (count > InlineCap) {
      heap_.assign(count, value);
      data_ = heap_.data();
      size_ = count;
    } else {
      data_ = InlineData();
      try {
        while (size_ < count) {
          std::construct_at(data_ + size_, value);
          ++size_;
        }
      } catch (...) {
        DestroyInline();
        throw;
      }
    }
  }

  // Fast resize when existing elements are already reset to default-constructed state (e.g. Null).
  void ResetPreservingCleared(std::size_t count) {
    if (count <= InlineCap && heap_.empty()) {
      while (size_ > count) {
        --size_;
        std::destroy_at(data_ + size_);
      }
      try {
        while (size_ < count) {
          std::construct_at(data_ + size_);
          ++size_;
        }
      } catch (...) {
        DestroyInline();
        throw;
      }
      return;
    }
    if (count > InlineCap && !heap_.empty()) {
      heap_.resize(count);
      data_ = heap_.data();
      size_ = count;
      return;
    }
    ResetDefault(count);
  }

 private:
  [[nodiscard]] T* InlineData() noexcept {
    return *std::launder(static_cast<RawArray*>(static_cast<void*>(raw_.data())));
  }

  void DestroyInline() noexcept {
    while (size_ > 0U) {
      --size_;
      std::destroy_at(data_ + size_);
    }
  }

  // Declared before data_ so raw_ is constructed before FixedSmallArray() initializes data_.
  alignas(T) std::array<std::byte, sizeof(T) * InlineCap> raw_;
  T* data_ = nullptr;
  std::size_t size_ = 0U;
  std::vector<T> heap_{};
};

using DispatchResult = Result<std::optional<VmStep>>;
inline constexpr std::size_t kSharedColumnThresholdBytes = 4'000U;

[[nodiscard]] inline Error VmError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

// Accessors for invariants statically proven by BytecodeProgram::Build()
// (program_descriptors.cpp, program_validation.cpp, program_dataflow.cpp)
// and Vm::Create().
template <typename Optional>
[[nodiscard]] inline decltype(auto) VerifiedOpen(Optional& opt) noexcept {
  assert(opt.has_value());
  return *opt;  // NOLINT(bugprone-unchecked-optional-access)
}

template <typename Optional>
[[nodiscard]] inline decltype(auto) VerifiedOpen(const Optional& opt) noexcept {
  assert(opt.has_value());
  return *opt;  // NOLINT(bugprone-unchecked-optional-access)
}

using modern_sqlite::EqualAsciiCaseInsensitive;

[[nodiscard]] inline std::size_t ValueByteSize(const SqlValue& value) noexcept {
  if (const auto text = value.text_value(); text.has_value()) {
    return text->bytes().size();
  }
  if (const auto blob = value.blob_value(); blob.has_value()) {
    return blob->size();
  }
  return 0;
}

[[nodiscard]] inline double NumericAsDouble(const SqlValue& value) noexcept {
  if (const auto integer = value.integer_value(); integer.has_value()) {
    return static_cast<double>(*integer);
  }
  return value.real_value().value_or(0.0);
}

[[nodiscard]] inline std::int64_t NumericAsInteger(const SqlValue& value) {
  return CoerceIntegerForBitwise(value);
}

[[nodiscard]] inline SqlTruthValue TruthValue(const SqlValue& value) noexcept {
  return EvaluateSqlTruth(value);
}

[[nodiscard]] inline std::string_view ConcatenationBytes(const SqlValue& value,
                                                         std::optional<SqlValue>& converted) {
  if (const auto text = value.text_value(); text.has_value()) {
    return text->bytes();
  }
  if (const auto blob = value.blob_value(); blob.has_value()) {
    return AsStringView(*blob);
  }
  converted.emplace(CastValue(value.Clone(), CastTarget::Text));
  return converted->text_value().value_or(Utf8View{}).bytes();
}

[[nodiscard]] inline std::int64_t BitwiseAnd(std::int64_t left, std::int64_t right) noexcept {
  const std::uint64_t result =
      std::bit_cast<std::uint64_t>(left) & std::bit_cast<std::uint64_t>(right);
  return std::bit_cast<std::int64_t>(result);
}

[[nodiscard]] inline std::int64_t BitwiseOr(std::int64_t left, std::int64_t right) noexcept {
  const std::uint64_t result =
      std::bit_cast<std::uint64_t>(left) | std::bit_cast<std::uint64_t>(right);
  return std::bit_cast<std::int64_t>(result);
}

[[nodiscard]] inline std::int64_t BitwiseNot(std::int64_t value) noexcept {
  return std::bit_cast<std::int64_t>(~std::bit_cast<std::uint64_t>(value));
}

struct ShiftArguments {
  std::int64_t value;
  std::int64_t count;
};

[[nodiscard]] inline std::int64_t ShiftInteger(ShiftArguments arguments, bool shift_left) noexcept {
  const std::int64_t value = arguments.value;
  const std::int64_t count = arguments.count;
  std::uint64_t amount = 0;
  if (count < 0) {
    shift_left = !shift_left;
    amount = count <= -64 ? 64U : static_cast<std::uint64_t>(-count);
  } else {
    amount = static_cast<std::uint64_t>(count);
    if (amount > 64U) {
      amount = 64U;
    }
  }

  if (amount == 0U) {
    return value;
  }
  if (shift_left) {
    if (amount >= 64U) {
      return 0;
    }
    const std::uint64_t shifted = std::bit_cast<std::uint64_t>(value) << amount;
    return std::bit_cast<std::int64_t>(shifted);
  }
  if (amount >= 64U) {
    return value < 0 ? -1 : 0;
  }
  if (value >= 0) {
    const std::uint64_t shifted = std::bit_cast<std::uint64_t>(value) >> amount;
    return std::bit_cast<std::int64_t>(shifted);
  }
  std::uint64_t shifted = std::bit_cast<std::uint64_t>(value) >> amount;
  shifted |= std::numeric_limits<std::uint64_t>::max() << (64U - amount);
  return std::bit_cast<std::int64_t>(shifted);
}

[[nodiscard]] inline SqlTruthValue LogicalBinary(SqlTruthValue left, SqlTruthValue right,
                                                 bool is_and) noexcept {
  if (is_and) {
    if (left == SqlTruthValue::False || right == SqlTruthValue::False) {
      return SqlTruthValue::False;
    }
    if (left == SqlTruthValue::Null || right == SqlTruthValue::Null) {
      return SqlTruthValue::Null;
    }
    return SqlTruthValue::True;
  }

  if (left == SqlTruthValue::True || right == SqlTruthValue::True) {
    return SqlTruthValue::True;
  }
  if (left == SqlTruthValue::Null || right == SqlTruthValue::Null) {
    return SqlTruthValue::Null;
  }
  return SqlTruthValue::False;
}

[[nodiscard]] inline std::optional<std::int64_t> LosslessRowId(const SqlValue& value) {
  if (value.type() == SqlValueType::Integer) {
    return value.integer_value();
  }
  if (value.type() == SqlValueType::Null || value.type() == SqlValueType::Blob) {
    return std::nullopt;
  }

  const SqlValue numeric = value.type() == SqlValueType::Text
                               ? ApplyAffinity(value.Clone(), TypeAffinity::Numeric)
                               : value.Clone();
  if (numeric.type() == SqlValueType::Integer) {
    return numeric.integer_value();
  }
  const auto real = numeric.real_value();
  if (!real.has_value() || !std::isfinite(*real)) {
    return std::nullopt;
  }
  const auto minimum = static_cast<double>(std::numeric_limits<std::int64_t>::min());
  const double maximum_exclusive = -minimum;
  if (*real < minimum || *real >= maximum_exclusive) {
    return std::nullopt;
  }
  const auto converted = static_cast<std::int64_t>(*real);
  if (static_cast<double>(converted) != *real) {
    return std::nullopt;
  }
  return converted;
}

enum class RowIdSeekDisposition : std::uint8_t {
  Seek,
  First,
  Last,
  Missing,
};

struct RowIdSeekTarget {
  RowIdSeekDisposition disposition = RowIdSeekDisposition::Missing;
  std::int64_t rowid = 0;
  BtreeSeekMode mode = BtreeSeekMode::Equal;
};

[[nodiscard]] inline RowIdSeekTarget NonNumericRowIdSeek(RowIdSeekMode mode) noexcept {
  switch (mode) {
    case RowIdSeekMode::Equal:
    case RowIdSeekMode::GreaterOrEqual:
    case RowIdSeekMode::Greater:
      return {};
    case RowIdSeekMode::LessOrEqual:
    case RowIdSeekMode::Less:
      return RowIdSeekTarget{.disposition = RowIdSeekDisposition::Last};
  }
  return {};
}

[[nodiscard]] inline BtreeSeekMode BtreeMode(RowIdSeekMode mode) noexcept {
  switch (mode) {
    case RowIdSeekMode::Equal:
      return BtreeSeekMode::Equal;
    case RowIdSeekMode::GreaterOrEqual:
      return BtreeSeekMode::GreaterOrEqual;
    case RowIdSeekMode::Greater:
      return BtreeSeekMode::Greater;
    case RowIdSeekMode::LessOrEqual:
      return BtreeSeekMode::LessOrEqual;
    case RowIdSeekMode::Less:
      return BtreeSeekMode::Less;
  }
  return BtreeSeekMode::Equal;
}

[[nodiscard]] inline RowIdSeekTarget ConvertRowIdSeek(const SqlValue& value, RowIdSeekMode mode) {
  if (mode == RowIdSeekMode::Equal) {
    const std::optional<std::int64_t> rowid = LosslessRowId(value);
    return rowid.has_value()
               ? RowIdSeekTarget{
                     .disposition = RowIdSeekDisposition::Seek,
                     .rowid = *rowid,
                     .mode = BtreeSeekMode::Equal,
                 }
               : RowIdSeekTarget{};
  }
  if (value.type() == SqlValueType::Null) {
    return {};
  }

  const SqlValue numeric = value.type() == SqlValueType::Text
                               ? ApplyAffinity(value.Clone(), TypeAffinity::Numeric)
                               : value.Clone();
  if (numeric.type() == SqlValueType::Integer) {
    const auto integer = numeric.integer_value();
    if (!integer.has_value()) {
      std::terminate();
    }
    return RowIdSeekTarget{
        .disposition = RowIdSeekDisposition::Seek,
        .rowid = *integer,
        .mode = BtreeMode(mode),
    };
  }
  if (numeric.type() != SqlValueType::Real) {
    return NonNumericRowIdSeek(mode);
  }
  const auto real_value = numeric.real_value();
  if (!real_value.has_value()) {
    std::terminate();
  }
  const double real = *real_value;
  if (std::isnan(real)) {
    return {};
  }
  const std::int64_t rowid = CoerceIntegerForBitwise(numeric);
  const std::strong_ordering comparison = CompareSqlIntegerAndReal(rowid, real);
  RowIdSeekMode adjusted = mode;
  if (comparison == std::strong_ordering::greater) {
    if (adjusted == RowIdSeekMode::Greater) {
      adjusted = RowIdSeekMode::GreaterOrEqual;
    } else if (adjusted == RowIdSeekMode::LessOrEqual) {
      adjusted = RowIdSeekMode::Less;
    }
  } else if (comparison == std::strong_ordering::less) {
    if (adjusted == RowIdSeekMode::GreaterOrEqual) {
      adjusted = RowIdSeekMode::Greater;
    } else if (adjusted == RowIdSeekMode::Less) {
      adjusted = RowIdSeekMode::LessOrEqual;
    }
  }
  return RowIdSeekTarget{
      .disposition = RowIdSeekDisposition::Seek,
      .rowid = rowid,
      .mode = BtreeMode(adjusted),
  };
}

[[nodiscard]] inline Result<SqlValue> ApplyTableRecordAffinity(SqlValue value,
                                                               TypeAffinity affinity,
                                                               RecordCodecOptions options) {
  if (affinity == TypeAffinity::Real) {
    if (value.type() == SqlValueType::Real && !std::isfinite(value.real_value().value_or(0.0))) {
      return value;
    }
    value = ApplyAffinity(std::move(value), TypeAffinity::Numeric);
    if (value.type() == SqlValueType::Integer) {
      auto serial_type = SelectRecordSerialType(value, options);
      if (!serial_type.has_value()) {
        return std::unexpected(std::move(serial_type.error()));
      }
      if (serial_type->code() == 6U) {
        return SqlValue::Real(static_cast<double>(value.integer_value().value_or(std::int64_t{0})));
      }
    }
    return value;
  }
  return ApplyAffinity(std::move(value), affinity);
}

[[nodiscard]] inline SqlValue ApplyRealStorageAffinity(SqlValue value) {
  if (value.type() == SqlValueType::Real && !std::isfinite(value.real_value().value_or(0.0))) {
    return value;
  }
  value = ApplyAffinity(std::move(value), TypeAffinity::Numeric);
  if (value.type() == SqlValueType::Integer) {
    return SqlValue::Real(static_cast<double>(value.integer_value().value_or(std::int64_t{0})));
  }
  return value;
}

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_VALUE_OPS_INTERNAL_HPP_
