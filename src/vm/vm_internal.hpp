#ifndef MODERN_SQLITE_SRC_VM_VM_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_VM_VM_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "../runtime/like_match.hpp"
#include "../runtime/sql_value_access.hpp"
#include "invocation_epoch.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "vm_fast_ops.hpp"
#include "vm_hash_group.hpp"
#include "vm_hash_join.hpp"

namespace modern_sqlite {
namespace vm_detail {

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

inline constexpr std::uint32_t kNoResolvedCallSlot = std::numeric_limits<std::uint32_t>::max();

struct ResolvedCall {
  std::uint32_t address = 0;
  const ScalarFunction* function = nullptr;
  const Collation* collation = nullptr;
  BuiltinScalarKind builtin_kind = BuiltinScalarKind::Other;
  bool is_pure_builtin = false;
  runtime_detail::CompiledLikePattern cached_like{};
};

struct InstructionLocation {
  std::uint32_t pc = 0;
  std::uint32_t bb = 0;
};

struct InsnPass1 {
  std::uint32_t bb = 0U;
  std::uint8_t is_leader = 0U;
  std::uint8_t elided_const = 0U;
};

struct RegPass1 {
  std::uint32_t write_count = 0U;
  std::uint32_t read_count = 0U;
  std::uint32_t sole_const_pc = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t def_bb = 0U;
  std::uint32_t min_read_bb = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t max_read_bb = 0U;
  std::uint16_t alias = 0U;
  std::uint8_t disqualified_cse = 0U;
  std::uint8_t disqualified_borrow = 0U;
};

struct ColumnFunctionConsumer {
  const ScalarFunction& function;
  RegisterId output;
  bool real_affinity;
  bool completed = false;
};

struct RuntimeAggregate {
  const AggregateFunction* function = nullptr;
  const Collation* collation = nullptr;
  std::optional<AggregateState> state{};
  bool defer_integer_overflow = false;
};

struct RuntimeWindowInvocation {
  const AggregateFunction* aggregate_function = nullptr;
  const Collation* aggregate_collation = nullptr;
  std::vector<const Collation*> partition_collations{};
  std::vector<const Collation*> order_collations{};
};

struct RuntimeWindow {
  std::vector<RuntimeWindowInvocation> invocations{};
};

struct RuntimeColumnCache {
  SharedByteBuffer bytes;
  FileOffset payload_offset{};
  std::uint32_t column = 0;
  std::uint32_t row_cache_counter = 0;
  std::uint32_t table_write_counter = 0;
};

struct RuntimeCursor {
  enum class RowState : std::uint8_t { Ordinary, VirtualNull, DeletedNull };
  using Storage =
      std::variant<std::monostate, TableBtreeCursor, IndexBtreeCursor, TableBtreeMutationCursor,
                   RelationId, std::unique_ptr<VirtualTableCursor>>;

  template <typename T>
  [[nodiscard]] T& VerifiedStorage() noexcept {
    auto* value = std::get_if<T>(&storage);
    if (value == nullptr) {
      assert(false && "BytecodeProgram::Build proves RuntimeCursor storage kind");
      std::unreachable();
    }
    return *value;
  }

  template <typename T>
  [[nodiscard]] const T& VerifiedStorage() const noexcept {
    const auto* value = std::get_if<T>(&storage);
    if (value == nullptr) {
      assert(false && "BytecodeProgram::Build proves RuntimeCursor storage kind");
      std::unreachable();
    }
    return *value;
  }

  void ClearRecordCache() noexcept {
    row_state = RowState::Ordinary;
    if (column_cache_status != 0U || fast_columns_ready) {
      columns.Invalidate();
    }
    row_bytes = {};
    fast_flat_row = nullptr;
    fast_flat_cols = 0;
    column_cache_status = 0;
    fast_row_counter = 0;
    has_fast_local_row = false;
    has_fast_rowid = false;
    fast_columns_ready = false;
    has_deferred_peek_rowid = false;
  }

  void ClearRecordCacheAndBytes() noexcept {
    ClearRecordCache();
    if (column_cache.bytes) {
      column_cache.bytes.reset();
    }
  }

  [[nodiscard]] bool IsClosed() const noexcept {
    return closed_reusable || std::holds_alternative<std::monostate>(storage);
  }

  void ReleaseStorageToReusePool() noexcept {
    if (closed_reusable) {
      return;
    }
    if (auto* tbl = std::get_if<TableBtreeCursor>(&storage); tbl != nullptr) {
      tbl->Close();
      closed_reusable = true;
      return;
    }
    if (auto* idx = std::get_if<IndexBtreeCursor>(&storage); idx != nullptr) {
      idx->CloseForReuse();
      closed_reusable = true;
      return;
    }
    storage = std::monostate{};
  }

  void ResetForProgramRebind() noexcept {
    storage = std::monostate{};
    closed_reusable = false;
    columns.Invalidate();
    ClearRecordCache();
    if (column_cache.bytes) {
      column_cache.bytes.reset();
    }
    row_state = RowState::Ordinary;
    peek_single_row_eligible = false;
    peek_single_row_active = false;
    peek_single_row_rowid.reset();
    peek_leaf_cache.Reset();
  }

  Storage storage;
  RecordColumnLayout columns;
  RuntimeColumnCache column_cache;
  ByteView row_bytes;
  const SqlValue* fast_flat_row = nullptr;
  std::uint32_t fast_flat_cols = 0;
  std::int64_t fast_rowid = 0;
  std::uint32_t column_cache_status = 0;
  std::uint32_t fast_row_counter = 0;
  RowState row_state = RowState::Ordinary;
  bool closed_reusable = false;
  bool has_fast_local_row = false;
  bool has_fast_rowid = false;
  bool fast_columns_ready = false;
  bool has_deferred_peek_rowid = false;
  bool peek_single_row_eligible = false;
  bool peek_single_row_active = false;
  std::optional<std::int64_t> peek_single_row_rowid{};
  TablePeekLeafCache peek_leaf_cache{};
};

struct RuntimeIndexRefill {
  IndexBtreeAppendCursor cursor;
  ByteBuffer previous_record{};
  std::size_t previous_size = 0;
  std::int64_t previous_rowid = 0;
  std::int64_t previous_int_key = 0;
  bool has_previous_int_key = false;
};

struct SorterRowCache {
  ByteView row_bytes{};
  RecordColumnLayout columns;
  bool has_row = false;
  bool columns_ready = false;

  void Invalidate() noexcept {
    row_bytes = {};
    columns.Invalidate();
    columns_ready = false;
    has_row = false;
  }
};

struct RuntimeWriteCursor {
  std::optional<TableBtreeWriter> table;
  std::optional<IndexBtreeWriter> index;
  std::optional<RuntimeIndexRefill> index_refill;
  std::optional<IndexComparisonInfo> cached_index_info;
  FastWriteRootHandle fast_root;
  bool fast_open = false;

  void CloseFast() noexcept {
    fast_open = false;
    if (index_refill.has_value() || table.has_value() || index.has_value()) [[unlikely]] {
      index_refill.reset();
      table.reset();
      index.reset();
    }
  }
};

struct Stat1PreviousField {
  ByteBuffer storage{};
  RecordFieldView value{};
};

struct Stat1Accumulator {
  explicit Stat1Accumulator(std::size_t physical_columns) : distinct_less(physical_columns, 0U) {}

  [[nodiscard]] Status Push(std::size_t first_changed) {
    if (first_changed >= distinct_less.size()) {
      return std::unexpected(VmError(ErrorCode::Misuse, "ANALYZE change boundary is invalid"));
    }
    if (rows == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(VmError(ErrorCode::TooLarge, "ANALYZE row count is exhausted"));
    }
    if (rows != 0U) {
      for (std::size_t field = first_changed; field < distinct_less.size(); ++field) {
        if (distinct_less[field] == std::numeric_limits<std::uint64_t>::max()) {
          return std::unexpected(
              VmError(ErrorCode::TooLarge, "ANALYZE distinct count is exhausted"));
        }
        ++distinct_less[field];
      }
    }
    ++rows;
    return {};
  }

  [[nodiscard]] Result<SqlValue> ResultText(std::size_t key_count, bool emit_empty,
                                            std::size_t maximum_bytes) const {
    if (rows == 0U && !emit_empty) {
      return SqlValue{};
    }
    constexpr std::size_t kMaximumStat1NumberBytes = 22;
    if (rows == 0U) {
      if (key_count > (maximum_bytes > 0U ? (maximum_bytes - 1U) / 2U : 0U) ||
          maximum_bytes == 0U) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "ANALYZE stat text exceeds the VM limit"));
      }
    } else if (maximum_bytes < kMaximumStat1NumberBytes ||
               key_count + 1U > maximum_bytes / kMaximumStat1NumberBytes) {
      return std::unexpected(
          VmError(ErrorCode::TooLarge, "ANALYZE stat text exceeds the VM limit"));
    }
    std::string stat = std::to_string(rows);
    for (std::size_t field = 0; field < key_count; ++field) {
      const std::uint64_t distinct = distinct_less[field] + 1U;
      std::uint64_t estimate = rows / distinct + static_cast<std::uint64_t>(rows % distinct != 0U);
      if (estimate == 2U &&
          rows <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) &&
          distinct <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        constexpr std::int64_t kNearUniqueRowScale = 10;
        constexpr std::int64_t kNearUniqueDistinctScale = 11;
        auto left = CheckedMultiply(static_cast<std::int64_t>(rows), kNearUniqueRowScale);
        auto right = CheckedMultiply(static_cast<std::int64_t>(distinct), kNearUniqueDistinctScale);
        if (!left.has_value() || !right.has_value()) {
          return std::unexpected(VmError(ErrorCode::TooLarge, "ANALYZE normalization overflow"));
        }
        if (*left <= *right) {
          estimate = 1U;
        }
      }
      stat.push_back(' ');
      stat.append(std::to_string(estimate));
    }
    return SqlValue::Text(std::move(stat));
  }

  std::uint64_t rows = 0;
  std::vector<std::uint64_t> distinct_less;
};

[[nodiscard]] inline Result<std::size_t> RetainStat1ChangedSuffix(
    const RecordPrefixView& record, std::span<Stat1PreviousField> previous,
    std::span<const IndexColumnOrder> columns, bool first_row) {
  if (record.field_count() < previous.size() || columns.size() < previous.size()) {
    return std::unexpected(VmError(ErrorCode::Corruption, "ANALYZE index row has too few fields"));
  }
  std::size_t first_changed = first_row ? 0U : previous.size();
  RecordCursor current = record.cursor();
  for (std::size_t field = 0; field < previous.size(); ++field) {
    const auto value = current.Next();
    if (!value.has_value()) {
      return std::unexpected(VmError(ErrorCode::Corruption, "ANALYZE index field is missing"));
    }
    if (first_changed == previous.size() &&
        CompareRecordFields(previous[field].value, *value, columns[field].collation()) ==
            std::weak_ordering::equivalent) {
      continue;
    }
    first_changed = std::min(first_changed, field);
    auto retained = value->CopyTo(previous[field].storage);
    if (!retained.has_value()) {
      return std::unexpected(std::move(retained.error()));
    }
    previous[field].value = *retained;
  }
  return first_changed;
}

}  // namespace vm_detail

struct Vm::Impl {
  enum class CoroutinePhase : std::uint8_t {
    Uninitialized,
    Running,
    Suspended,
    Ended,
    Cancelled,
  };

  struct CoroutineContinuation {
    InstructionAddress resume_address{0};
    InstructionAddress return_address{0};
    InstructionAddress exhausted_target{0};
    CoroutinePhase phase = CoroutinePhase::Uninitialized;
  };

  struct SubroutineContinuation {
    SubroutineId subroutine;
    InstructionAddress return_address;
  };

  Impl(const BytecodeProgram& program, VmEnvironment environment, VmLimits limits);

  ~Impl();

  void DetachForPool() noexcept;
  [[nodiscard]] Status Rebind(const BytecodeProgram& program, VmEnvironment environment,
                              VmLimits limits);

  [[nodiscard]] Status Initialize();
  [[nodiscard]] Status InitializeColdDescriptorCollations();
  [[nodiscard]] Status InitializeColdAggregateAndWindowConfigs();
  [[nodiscard]] Status InitializeSlowInstructionScan();

  [[nodiscard]] Status AttachExecutionContext(VmExecutionContext context);

  [[nodiscard]] bool TryAttachExecutionContextFast(VmExecutionContext context) noexcept;

  [[nodiscard]] Status DetachExecutionContext();

  [[nodiscard]] bool TryDetachExecutionContextFast() noexcept;

  [[nodiscard]] Status Bind(ParameterId parameter, const SqlValue& value);

  [[nodiscard]] Status BindInt64(ParameterId parameter, std::int64_t value);

  [[nodiscard]] bool TryBindInt64Fast(ParameterId parameter, std::int64_t value) noexcept;
  [[nodiscard]] bool TryBindTextFast(ParameterId parameter, std::string_view text) noexcept;

  [[nodiscard]] Status TransferBindingsFrom(Impl& source);

  [[nodiscard]] Status ClearBindings();

  [[nodiscard]] Result<VmStep> Step();
  [[nodiscard]] bool StepFast(VmStep& out);
  [[nodiscard]] bool has_pending_fast_error() const noexcept {
    return pending_fast_error_.has_value();
  }
  [[nodiscard]] Error TakePendingFastError() {
    if (pending_fast_error_.has_value()) {
      Error err = std::move(*pending_fast_error_);
      pending_fast_error_.reset();
      return err;
    }
    return vm_detail::VmError(ErrorCode::Internal, "missing pending VM error");
  }
  [[nodiscard]] bool FailFast(Error error) noexcept {
    ClearExecution();
    state_ = VmState::Error;
    pending_fast_error_ = std::move(error);
    return false;
  }
  void FailForExceptionWithOom() noexcept {
    ClearExecution();
    state_ = VmState::Error;
    pending_fast_error_ = Error::OutOfMemory();
  }

  [[nodiscard]] Status Reset();

  [[nodiscard]] bool TryResetFast() noexcept;

  [[nodiscard]] std::span<const SqlValue> row() const noexcept;

  [[nodiscard]] std::span<const SqlValue> bindings() const noexcept;

  [[nodiscard]] Result<VmStep> Fail(Error error) noexcept;

  void FailForException() noexcept;

  [[nodiscard]] Status ValidateSchema(const Pager& pager,
                                      std::optional<std::uint64_t> catalog_generation);

  [[nodiscard]] Result<const Collation*> RegisteredCollation(std::string_view name) const;

  [[nodiscard]] Result<const Collation*> ResolveCollation(SymbolId symbol);

  [[nodiscard]] Result<const Collation*> ResolveCollationFast(SymbolId symbol) {
    if (const Collation* cached = resolved_collations_[symbol.value()]; cached != nullptr)
        [[likely]] {
      return cached;
    }
    return ResolveCollation(symbol);
  }

  [[nodiscard]] const Collation& CollationFor(SymbolId symbol) const noexcept;

  [[nodiscard]] Result<IndexComparisonInfo> RuntimeIndexInfo(
      std::span<const IndexColumnMetadata> metadata, std::size_t key_field_count,
      bool creating = false) const;

  [[nodiscard]] IndexColumnOrder RuntimeOrderingColumn(const OrderingColumnMetadata& column,
                                                       bool legacy_index = false) const noexcept;

  [[nodiscard]] std::vector<IndexColumnOrder> RuntimeOrderingColumns(
      std::span<const OrderingColumnMetadata> metadata, bool legacy_index = false) const;

  [[nodiscard]] RecordSorterDescriptor RuntimeOrderingDescriptor(
      const OrderingRecordDescriptor& descriptor) const;

  [[nodiscard]] EphemeralRelationDescriptor RuntimeRelationDescriptor(
      const OrderingRecordDescriptor& descriptor) const;

  [[nodiscard]] vm_detail::DispatchResult Dispatch(std::uint32_t address,
                                                   const Instruction& instruction);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const LoadConstantInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const LoadParameterInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CurrentTimeInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const HaltConstraintInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const RaiseInstruction& operation);
  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const StrictTypeCheckInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const CopyInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const EncodeRecordInstruction& operation);

  void MoveRegisters(RegisterId first_input, RegisterId first_output, std::uint32_t count) noexcept;

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const MoveInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const UnaryInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult ExecuteArithmetic(const BinaryInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult ExecuteConcatenate(const BinaryInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult ExecuteBitwise(const BinaryInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult ExecuteLogical(const BinaryInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const BinaryInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ApplyAffinityInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const MustBeIntegerInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RealAffinityInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RealStorageAffinityInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const CastInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CompareInstruction& operation);

  [[nodiscard]] Result<const vm_detail::ResolvedCall*> ResolvedScalarCall(
      std::uint32_t address) const;

  [[nodiscard]] vm_detail::DispatchResult InvokeScalar(const vm_detail::ResolvedCall& call,
                                                       std::span<const SqlValue> arguments,
                                                       RegisterId output);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t address,
                                                  const CallScalarInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t address,
                                                  const CallColumnScalarInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenAggregateInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const StepAggregateInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const FinalizeAggregateInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ResetAggregateInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseAggregateInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const EvaluateWindowInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const JumpInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const OnceInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CallSubroutineInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ReturnSubroutineInstruction&);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InitCoroutineInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ResumeCoroutineInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t address,
                                                  const YieldCoroutineInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t address,
                                                  const EndCoroutineInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CancelCoroutineInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const JumpIfInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenReadCursorInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenMutationCursorInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseCursorInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NullRowInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenWriteCursorInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseWriteCursorInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ResolveInsertRowIdInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const FilterVirtualCursorInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const BuildTableRecordInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckInsertRowIdInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckRowIdExistsInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(
      std::uint32_t, const FindUniqueIndexConflictInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const DeleteConflictingRowInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const LoadAutoIncrementInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(
      std::uint32_t, const UpdateAutoIncrementMaxInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const StoreAutoIncrementInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckUpdateRowIdInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckUniqueIndexInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertIndexInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertSorterIndexInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const DeleteIndexInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertTableInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const DeleteTableInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const DeleteCurrentTableInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const UpdateCurrentTableInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const UpdateTableInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const EnsureDatabaseInitializedInstruction&);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CreateTableRootInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CreateIndexRootInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ClearStat1Instruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ComputeIndexStat1Instruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ComputeTableStat1Instruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(
      std::uint32_t, const IncrementSchemaCookieInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RewindInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const NextInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const LastInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const PreviousInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const ClearRowIdListInstruction&);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const AppendRowIdListInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RewindRowIdListInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NextRowIdListInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const SeekRowIdInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const SeekTableRowIdInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const SeekIndexInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckIndexRangeInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(
      std::uint32_t, const ReadFieldInstruction& operation,
      vm_detail::ColumnFunctionConsumer* consumer = nullptr);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ReadRowIdInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ResultRowInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenSorterInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertSorterInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertEncodedSorterInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RewindSorterInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ReadSorterFieldInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NextSorterInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ResetSorterInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseSorterInstruction& operation);

  [[nodiscard]] Result<std::size_t> ReadTopNBound(RegisterId input) const;

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertEncodedTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RewindTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ReadTopNFieldInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NextTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ResetTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseTopNInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenHashGroupInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const StepHashGroupInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RewindHashGroupInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ReadHashGroupFieldInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NextHashGroupInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseHashGroupInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const BuildHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const SealHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ProbeHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NextHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ReadHashJoinFieldInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NullHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseHashJoinInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const OpenRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const InsertRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ContainsRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const DeleteRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const RewindRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ReadRelationFieldInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const NextRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const PopRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const ResetRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CloseRelationInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CheckRelationLookupInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(
      std::uint32_t address, const CheckRelationMembershipInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(
      std::uint32_t, const ProbeRelationMembershipInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const SealRelationInstruction& operation);

  template <typename Operation>
    requires(std::is_same_v<Operation, SeekRelationPrefixInstruction> ||
             std::is_same_v<Operation, NextRelationPrefixInstruction>)
  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const Operation& operation) {
    vm_detail::RuntimeCursor& runtime = Cursor(operation.cursor);
    if constexpr (std::is_same_v<Operation, NextRelationPrefixInstruction>) {
      if (runtime.row_state != vm_detail::RuntimeCursor::RowState::Ordinary) {
        runtime.ClearRecordCache();
        return std::nullopt;
      }
    }
    runtime.ClearRecordCache();
    const RelationId id = runtime.VerifiedStorage<RelationId>();
    EphemeralRelation& relation = Relation(id);
    const auto key = std::span<const SqlValue>{registers_}.subspan(operation.first_key.value(),
                                                                   operation.key_count);
    auto positioned = [&]() -> Result<bool> {
      if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
        return relation.SeekPrefix(key);
      } else {
        return relation.NextPrefix(key);
      }
    }();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
    if constexpr (std::is_same_v<Operation, SeekRelationPrefixInstruction>) {
      if (!*positioned) {
        program_counter_ = operation.missing_target.value();
      }
    } else if (*positioned) {
      program_counter_ = operation.next_target.value();
    }
    return std::nullopt;
  }

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t,
                                                  const CompareRecordsInstruction& operation);

  [[nodiscard]] vm_detail::DispatchResult Execute(std::uint32_t, const HaltInstruction&);

  [[nodiscard]] vm_detail::DispatchResult CopyRegister(RegisterId destination,
                                                       const SqlValue& source);

  [[nodiscard]] vm_detail::DispatchResult SetNullRegister(RegisterId destination);

  [[nodiscard]] vm_detail::DispatchResult SetRegister(RegisterId destination, std::int64_t value);

  [[nodiscard]] vm_detail::DispatchResult SetRegister(RegisterId destination, double value);

  [[nodiscard]] vm_detail::DispatchResult SetRegister(RegisterId destination, SqlTruthValue value);

  [[nodiscard]] vm_detail::DispatchResult SetRegister(RegisterId destination, SqlValue value);

  [[nodiscard]] vm_detail::DispatchResult SetRecordField(RegisterId destination,
                                                         const RecordFieldView& field);

  [[nodiscard]] const SqlValue& Register(RegisterId register_id) const noexcept {
    return registers_[register_id.value()];
  }

  [[nodiscard]] vm_detail::RuntimeCursor& Cursor(CursorId cursor_id) noexcept {
    return cursors_[cursor_id.value()];
  }

  [[nodiscard]] EphemeralRelation& Relation(RelationId id) noexcept {
    return vm_detail::VerifiedOpen(relations_[id.value()]);
  }

  void InvalidateRelationBorrower(RelationId id) noexcept;

  [[nodiscard]] vm_detail::RuntimeWriteCursor& WriteCursor(WriteCursorId cursor_id) noexcept {
    return write_cursors_[cursor_id.value()];
  }
  void DeactivatePeekSingleRowCursor(vm_detail::RuntimeCursor& rt) noexcept {
    if (rt.peek_single_row_active) {
      rt.peek_single_row_active = false;
      rt.peek_single_row_rowid.reset();
      rt.peek_leaf_cache.Reset();
      if (peek_single_row_active_count_ > 0U) {
        --peek_single_row_active_count_;
      }
    }
  }
  [[nodiscard]] Result<bool> TryOpenPeekSingleRowCursor(CursorId cursor_id);
  [[nodiscard]] bool TryPeekSingleRowLookup(CursorId cursor_id, std::int64_t key_int,
                                            bool& found_out);
  [[nodiscard]] Result<TableBtreeWriter*> RequireTableWriter(WriteCursorId cursor_id);
  [[nodiscard]] Result<IndexBtreeWriter*> RequireIndexWriter(WriteCursorId cursor_id);
  [[nodiscard]] Status MaterializePeekSingleRowCursor(CursorId cursor_id,
                                                      std::optional<std::int64_t> seek_rowid);
  [[nodiscard]] Status OpenReadCursorMaterialized(CursorId cursor_id);
  [[nodiscard]] vm_detail::DispatchResult ExecuteReadFieldSlow(
      const ReadFieldInstruction& operation, vm_detail::ColumnFunctionConsumer* consumer);

  [[nodiscard]] static bool HasPhysicalNeighbor(const vm_detail::RuntimeCursor& runtime) noexcept;

  [[nodiscard]] Status RestoreMovedCursor(vm_detail::RuntimeCursor& runtime);

  [[nodiscard]] Result<bool> PrepareCursorStep(vm_detail::RuntimeCursor& runtime);

  [[nodiscard]] Result<std::pair<ByteView, ByteCount>> BorrowRecordPayload(
      vm_detail::RuntimeCursor& runtime);

  [[nodiscard]] Status ReadRecordPayload(vm_detail::RuntimeCursor& runtime, ByteOffset offset,
                                         MutableByteView destination);

  [[nodiscard]] Result<std::optional<RecordColumnField>> ReadRecordFieldLayout(
      vm_detail::RuntimeCursor& runtime, std::uint32_t field_index);

  [[nodiscard]] Result<bool> ReadSharedRecordField(vm_detail::RuntimeCursor& runtime,
                                                   std::uint32_t field_index,
                                                   const RecordColumnField& field,
                                                   RegisterId output);

  [[nodiscard]] Result<bool> ReadRecordField(vm_detail::RuntimeCursor& runtime,
                                             std::uint32_t field_index, RegisterId output,
                                             vm_detail::ColumnFunctionConsumer* consumer = nullptr);

  [[nodiscard]] BtreeDatabase* DatabaseFor(std::uint16_t database_index) const noexcept {
    if (database_index == 0U) {
      return database_;
    }
    for (const VmAttachedDatabase& extra : extra_databases_) {
      if (extra.database_index == database_index) {
        return extra.database;
      }
    }
    return nullptr;
  }

  [[nodiscard]] Pager* PagerFor(std::uint16_t database_index) const noexcept {
    if (database_index == 0U) {
      return pager_;
    }
    for (const VmAttachedDatabase& extra : extra_databases_) {
      if (extra.database_index == database_index) {
        return extra.pager;
      }
    }
    return nullptr;
  }

  [[nodiscard]] TransactionWriter* WriterFor(std::uint16_t database_index) const noexcept {
    if (database_index == 0U) {
      return writer_;
    }
    for (const VmAttachedDatabase& extra : extra_databases_) {
      if (extra.database_index == database_index) {
        return extra.writer;
      }
    }
    return nullptr;
  }

  void ClearRow() noexcept;

  [[nodiscard]] Result<StatementTemporaryStorage*> EnsureStatementTemporaryStorage();

  void CloseCapabilities(std::optional<CoroutineId> scope) noexcept;

  void ClearExecution() noexcept;

  void BuildFastOps();
  [[nodiscard]] bool TryRunFastOps(VmStep& step_out);
  [[nodiscard]] Status InsertTopNValues(TopNId top_n, std::span<const SqlValue> values);
  [[nodiscard]] Status ExecFastApplyAffinity(const vm_detail::FastOp& op);
  [[nodiscard]] Status ExecFastInsertTopN(const vm_detail::FastOp& op);
  [[nodiscard]] Result<bool> ExecFastCheckTopN(const vm_detail::FastOp& op);
  [[nodiscard]] Status ExecFastInsertRelation(const vm_detail::FastOp& op, bool& duplicate_out);
  [[nodiscard]] Result<std::uint8_t> ExecFastProbeRelationMembership(const vm_detail::FastOp& op);
  [[nodiscard]] Result<bool> ExecFastOpenRead(const vm_detail::FastOp& op);
  [[nodiscard]] Result<bool> ExecFastNullRow(const vm_detail::FastOp& op);
  [[nodiscard]] std::uint8_t ExecFastCheckIndexRange1(const vm_detail::FastOp& op,
                                                      bool allow_format4_ints) noexcept;
  [[nodiscard]] bool TryPopulateFastRowForReadField(CursorId cursor_id,
                                                    vm_detail::RuntimeCursor& rt) noexcept;
  [[nodiscard]] std::uint8_t ExecFastSeekIndex1(const vm_detail::FastOp& op, bool any_peek_used);
  [[nodiscard]] Status ExecFastReadHashJoinField(const vm_detail::FastOp& op);
  [[nodiscard]] Result<bool> ExecFastCallColumnScalar(const vm_detail::FastOp& op,
                                                      bool allow_format4_ints);
  [[nodiscard]] Result<bool> ExecFastCallScalarCold(const vm_detail::FastOp& op,
                                                    BuiltinScalarKind bkind);
  enum class FastStepOutcome : std::uint8_t {
    Jumped,
    Exhausted,
    NeedFallback,
  };

  struct FastNonBatchStepResult {
    FastStepOutcome outcome = FastStepOutcome::NeedFallback;
    bool borrowed_batch = false;
    bool is_table = false;
    BtreeLeafBatch batch{};
  };

  enum class FastHandledOutcome : std::uint8_t {
    Handled,
    NeedFallback,
    Failed,
  };

  enum class FastJumpWriteOutcome : std::uint8_t {
    Failed,
    Continued,
    Jumped,
    ReloadPc,
  };

  struct FastStepLoc {
    std::uint32_t orig_pc;
    std::uint64_t step_count;
  };

  struct PureScalarCallArgs {
    RegisterId output;
    RegisterId first_arg;
    std::uint32_t arg_count;
    FastStepLoc loc;
  };

  struct FastTableMutationFinish {
    bool publish_change = true;
    std::optional<std::int64_t> last_insert_rowid{};
    int update_hook_op = 0;
    std::int64_t hook_rowid = 0;
  };

  void FlushInstructionCounters(std::uint64_t step_count) noexcept {
    if (step_count != 0U) {
      constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
      if (step_count >= kMaxU64 - executed_instruction_count_) {
        executed_instruction_count_ = kMaxU64;
      } else {
        executed_instruction_count_ += step_count;
      }
      MODERN_SQLITE_RECORD_COUNTER(instrumentation::Counter::VmInstructions, step_count);
    }
  }

  [[nodiscard]] bool IsBackwardInterrupted(const vm_detail::FastOp& op) const noexcept {
    return (op.flags & vm_detail::kFastOpFlagBackward) != 0U && interrupt_flag_ != nullptr &&
           interrupt_flag_->load(std::memory_order_relaxed);
  }

  [[nodiscard]] bool FailFastStep(std::uint32_t orig_pc, Error&& error,
                                  std::uint64_t step_count) noexcept;
  [[nodiscard]] bool FailStepCode(std::uint32_t next_pc, ErrorCode code, std::uint64_t step_count,
                                  const char* message);
  [[nodiscard]] bool FailFastInterrupted(std::uint32_t orig_pc, std::uint64_t step_count);
  [[nodiscard]] bool ExecFastReadRowIdSlow(const vm_detail::FastOp& op, std::uint64_t step_count,
                                           bool& handled_out);
  [[nodiscard]] bool ExecFastOrigJumpFallback(const vm_detail::FastOp& op, std::uint64_t step_count,
                                              bool& jumped_out);
  [[nodiscard]] bool ExecFastOrigCursorStepFallback(const vm_detail::FastOp& op,
                                                    std::uint64_t step_count);
  [[nodiscard]] FastNonBatchStepResult ExecFastNextNonBatch(const vm_detail::FastOp& op,
                                                            bool borrow_batch) noexcept;
  [[nodiscard]] FastNonBatchStepResult ExecFastPreviousNonBatch(
      const vm_detail::FastOp& op) noexcept;
  [[nodiscard]] bool ExecFastRewindRelation(const vm_detail::FastOp& op, bool& jumped_out) noexcept;
  [[nodiscard]] bool ExecFastClose(const vm_detail::FastOp& op, std::uint64_t step_count);
  [[nodiscard]] bool ExecFastMaterializeDeferredPeek(vm_detail::RuntimeCursor& crt,
                                                     FastStepLoc loc);
  [[nodiscard]] bool ExecFastInvokePureScalar(const vm_detail::ResolvedCall& call,
                                              PureScalarCallArgs args);
  [[nodiscard]] bool ExecFastCopyFlatValue(const vm_detail::FastOp& op,
                                           std::uint64_t step_instruction_count, SqlValue& dst,
                                           const SqlValue& src);
  [[nodiscard]] bool ExecFastStepHashGroupSlow(const vm_detail::FastOp& op,
                                               std::uint64_t step_count);
  [[nodiscard]] bool ExecFastBuildHashJoin(const vm_detail::FastOp& op, std::uint64_t step_count);
  [[nodiscard]] bool ExecFastProbeHashJoinSlow(const vm_detail::FastOp& op,
                                               std::uint64_t step_count, bool& matched_out);
  [[nodiscard]] bool ExecFastNextHashJoinSlow(const vm_detail::FastOp& op, std::uint64_t step_count,
                                              bool& matched_out);
  [[nodiscard]] bool ExecFastOrigDispatch(const vm_detail::FastOp& op, std::uint64_t step_count);
  [[nodiscard]] bool ExecFastPatchedBinary(const vm_detail::FastOp& op, std::uint64_t step_count);
  [[nodiscard]] bool ExecFastPatchedUnary(const vm_detail::FastOp& op, std::uint64_t step_count);
  [[nodiscard]] bool ExecFastPatchedCompare(const vm_detail::FastOp& op, std::uint64_t step_count);
  [[nodiscard]] bool ExecFastPatchedCompareJump(const vm_detail::FastOp& op,
                                                std::uint64_t step_count, bool jump_on_match,
                                                bool jump_on_null, bool& taken_out);
  [[nodiscard]] bool ExecFastPatchedCopyOrRealAffinity(const vm_detail::FastOp& op,
                                                       std::uint64_t step_count);
  [[nodiscard]] bool ExecFastReadFieldFallback(const vm_detail::FastOp& op,
                                               std::uint64_t step_count, bool any_peek_used);
  [[nodiscard]] bool ExecFastCopyRecordBytes(const vm_detail::FastOp& op, std::uint64_t step_count,
                                             SqlValue& dst, const std::byte* data,
                                             std::size_t size_and_is_text);
  [[nodiscard]] bool ExecFastInsertSorterSlow(const vm_detail::FastOp& op, std::uint64_t step_count,
                                              RecordSorter& runtime,
                                              std::span<const SqlValue> values);
  [[nodiscard]] bool FinishFastTableMutation(const vm_detail::FastOp& op, std::uint64_t step_count,
                                             const FastTableMutationFinish& info);
  [[nodiscard]] FastHandledOutcome ExecFastTryWriteOp(const vm_detail::FastOp& op,
                                                      std::uint64_t step_count);
  [[nodiscard]] bool ExecFastWriteFallback(const vm_detail::FastOp& op, std::uint64_t step_count);
  [[nodiscard]] FastJumpWriteOutcome ExecFastJumpWriteAndFallback(const vm_detail::FastOp& op,
                                                                  std::uint64_t step_count);
  [[nodiscard]] FastHandledOutcome ExecFastTryOpenOrNullRow(const vm_detail::FastOp& op,
                                                            std::uint64_t step_count);
  [[nodiscard]] bool ExecFastOpenOrNullRowFallback(const vm_detail::FastOp& op,
                                                   std::uint64_t step_count);
  [[nodiscard]] bool ExecFastAggregateControl(const vm_detail::FastOp& op,
                                              std::uint64_t step_count);
  [[nodiscard]] bool ExecFastColdRelationOp(const vm_detail::FastOp& op, std::uint64_t step_count,
                                            bool& jumped_out);
  [[nodiscard]] bool ExecFastFallbackOrig(const vm_detail::FastOp& op, std::uint64_t step_count,
                                          bool any_peek_used, bool& returned_step_out,
                                          VmStep& step_out);
  [[nodiscard]] bool TryBuildFastOpsSafe() noexcept;

  [[nodiscard]] bool CheckProgressCallback(std::uint64_t delta_ops) noexcept;

  const BytecodeProgram* program_;
  BtreeDatabase* database_ = nullptr;
  Pager* pager_ = nullptr;
  std::optional<std::uint64_t> catalog_generation_;
  TransactionWriter* writer_ = nullptr;
  const TemporaryStorageFactory* temporary_storage_ = nullptr;
  const std::atomic<bool>* interrupt_flag_ = nullptr;
  const VmProgressHandler* progress_handler_ = nullptr;
  const VmUpdateHook* update_hook_ = nullptr;

  void NotifyUpdateHook(int op, std::int64_t rowid) noexcept {
    if (update_hook_ != nullptr && update_hook_->callback != nullptr &&
        !program_->mutation_result().target_table_name.empty()) {
      update_hook_->callback(update_hook_->user_data, op,
                             program_->mutation_result().target_schema_name.c_str(),
                             program_->mutation_result().target_table_name.c_str(), rowid);
    }
  }
  std::uint64_t progress_op_accum_ = 0U;
  const FunctionRegistry* functions_;
  std::span<const Collation* const> available_collations_;
  const VirtualTableRegistry* virtual_tables_;
  VmLimits limits_;
  vm_detail::FixedSmallArray<SqlValue, 32U> registers_;
  vm_detail::FixedSmallArray<SqlValue, 8U> parameters_;
  vm_detail::FixedSmallArray<vm_detail::RuntimeCursor, 4U> cursors_;
  std::vector<vm_detail::RuntimeWriteCursor> write_cursors_;
  std::optional<StatementTemporaryStorage> statement_temporary_storage_;
  std::vector<std::optional<RecordSorter>> sorters_;
  std::vector<vm_detail::SorterRowCache> sorter_caches_;
  std::vector<std::optional<BoundedTopN>> top_ns_;
  std::vector<vm_detail::ResolvedHashGroupConfig> hash_group_configs_;
  std::vector<std::optional<vm_detail::RuntimeHashGroup>> hash_groups_;
  std::vector<vm_detail::ResolvedHashJoinConfig> hash_join_configs_;
  std::vector<std::optional<vm_detail::RuntimeHashJoin>> hash_joins_;
  bool deferred_sum_overflow_ = false;
  std::uint32_t peek_single_row_active_count_ = 0U;
  struct WindowRelationSubtypeState {
    bool track = false;
    std::uint32_t field_count = 0U;
    std::size_t row_count = 0U;
    std::vector<std::uint8_t> subtypes{};

    void ClearData() noexcept {
      field_count = 0U;
      row_count = 0U;
      subtypes.clear();
    }
  };

  void InitWindowSubtypeTracking() noexcept;
  void ClearRelationSubtypes(RelationId id) noexcept {
    if (id.value() < relation_subtypes_.size()) {
      relation_subtypes_[id.value()].ClearData();
    }
  }
  [[nodiscard]] Status RecordRelationRowSubtypes(RelationId id,
                                                 std::span<const SqlValue> values) noexcept {
    if (id.value() >= relation_subtypes_.size()) {
      return {};
    }
    WindowRelationSubtypeState& st = relation_subtypes_[id.value()];
    if (!st.track) {
      return {};
    }
    try {
      if (st.subtypes.empty()) {
        bool any_nonzero = false;
        for (const SqlValue& v : values) {
          if (v.subtype() != 0U) {
            any_nonzero = true;
            break;
          }
        }
        if (!any_nonzero) {
          ++st.row_count;
          return {};
        }
        st.field_count = static_cast<std::uint32_t>(values.size());
        if (st.field_count != 0U &&
            st.row_count > (std::numeric_limits<std::size_t>::max() / st.field_count) - 1U) {
          return std::unexpected(Error::OutOfMemory());
        }
        st.subtypes.assign(st.row_count * st.field_count, 0U);
      } else if (st.field_count != 0U &&
                 st.row_count >= std::numeric_limits<std::size_t>::max() / st.field_count) {
        return std::unexpected(Error::OutOfMemory());
      }
      for (std::size_t i = 0U; i < st.field_count; ++i) {
        st.subtypes.push_back(i < values.size() ? values[i].subtype() : 0U);
      }
      ++st.row_count;
      return {};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  std::vector<std::optional<EphemeralRelation>> relations_;
  std::vector<WindowRelationSubtypeState> relation_subtypes_;
  vm_detail::FixedSmallArray<vm_detail::RuntimeAggregate, 4U> aggregates_;
  std::vector<vm_detail::RuntimeWindow> windows_;
  std::vector<std::vector<RecordValueComparisonKey>> record_comparison_columns_;
  std::vector<CoroutineContinuation> coroutines_;
  vm_detail::FixedSmallArray<std::uint32_t, 8U> once_epochs_;
  vm_detail::FixedSmallArray<const Collation*, 8U> resolved_collations_;
  std::vector<vm_detail::ResolvedCall> resolved_calls_;
  std::vector<std::uint32_t> resolved_call_slots_;
  vm_detail::VmFastOpProgram fast_ops_;
  std::uint32_t fast_ops_loop_ticks_ = 0U;
  bool fast_ops_attempted_ = false;
  bool fast_ops_constants_loaded_ = false;
  RecordCodecOptions record_options_;
  VmState state_ = VmState::Ready;
  VmFailureAction failure_action_ = VmFailureAction::Abort;
  bool schema_expired_ = false;
  std::uint32_t program_counter_ = 0;
  std::uint32_t invocation_epoch_ = 0;
  std::uint32_t row_first_ = 0;
  std::uint32_t row_count_ = 0;
  std::uint64_t executed_instruction_count_ = 0;
  std::uint64_t change_count_ = 0;
  std::optional<std::int64_t> last_insert_rowid_event_;
  std::optional<std::uint64_t> execution_data_version_;
  std::optional<std::uint64_t> attached_data_version_;
  std::vector<SqlValue> record_build_scratch_{};
  ByteBuffer record_build_buffer_{};
  [[nodiscard]] std::uint64_t CurrentCursorInvalidationEpoch() const noexcept {
    std::uint64_t epoch = database_ != nullptr ? database_->cursor_invalidation_epoch() : 0U;
    if (!extra_databases_.empty()) [[unlikely]] {
      for (const VmAttachedDatabase& extra : extra_databases_) {
        if (extra.database != nullptr) {
          epoch += extra.database->cursor_invalidation_epoch();
        }
      }
    }
    return epoch;
  }

  void SyncExternalCursorInvalidation() noexcept {
    const std::uint64_t epoch = CurrentCursorInvalidationEpoch();
    if (epoch == cursor_invalidation_epoch_) [[likely]] {
      return;
    }
    cursor_invalidation_epoch_ = epoch;
    column_cache_counter_ = (column_cache_counter_ + 2U) | 1U;
    fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    ++column_write_counter_;
    has_last_table_leaf_hint_ = false;
    for (auto& rt : cursors_) {
      rt.has_fast_local_row = false;
      rt.has_fast_rowid = false;
      rt.fast_columns_ready = false;
      rt.column_cache_status = 0U;
      rt.row_bytes = {};
      rt.columns.Invalidate();
      rt.peek_leaf_cache.Reset();
    }
  }

  void PrimeFastLocalRow(vm_detail::RuntimeCursor& rt, ByteView local,
                         std::optional<std::int64_t> rowid) noexcept {
    if (rt.column_cache_status != 0U) {
      rt.columns.Invalidate();
      rt.column_cache_status = 0U;
    }
    rt.row_bytes = local;
    rt.fast_row_counter = fast_row_epoch_;
    rt.has_fast_local_row = true;
    rt.has_fast_rowid = rowid.has_value();
    if (rowid.has_value()) {
      rt.fast_rowid = *rowid;
    }
    rt.fast_columns_ready = false;
  }

  [[nodiscard]] std::optional<TableLeafHint> TryMatchTableLeafHint(
      PageNumber root_page, std::int64_t rowid) const noexcept {
    if (has_last_table_leaf_hint_ && last_table_root_ == root_page && last_table_rowid_ == rowid &&
        last_table_write_counter_ == column_write_counter_ && pager_ != nullptr &&
        last_table_data_version_ == pager_->data_version()) {
      return TableLeafHint{
          .leaf_page = last_table_leaf_,
          .cell_index = last_table_cell_index_,
      };
    }
    return std::nullopt;
  }

  [[nodiscard]] bool TryMatchTableLeafPayload(PageNumber root_page, std::int64_t rowid,
                                              ByteView& payload_out) const noexcept {
    if (has_last_table_leaf_hint_ && last_table_has_payload_ && last_table_root_ == root_page &&
        last_table_rowid_ == rowid && last_table_fast_row_epoch_ == fast_row_epoch_ &&
        last_table_write_counter_ == column_write_counter_ && pager_ != nullptr &&
        last_table_data_version_ == pager_->data_version()) {
      if (const PageFrame* const frame = pager_->TryPeekCachedFrame(last_table_leaf_);
          frame != nullptr) [[likely]] {
        const ByteView bytes = frame->bytes();
        if (last_table_payload_offset_ <= bytes.size() &&
            last_table_payload_size_ <= bytes.size() - last_table_payload_offset_) [[likely]] {
          payload_out = bytes.subspan(last_table_payload_offset_, last_table_payload_size_);
          return true;
        }
      }
    }
    return false;
  }

  void RecordTableLeafHint(PageNumber root_page, TableLeafHint hint, std::int64_t rowid) noexcept {
    if (hint.leaf_page.value() != 0U && pager_ != nullptr) {
      last_table_root_ = root_page;
      last_table_leaf_ = hint.leaf_page;
      last_table_cell_index_ = hint.cell_index;
      last_table_rowid_ = rowid;
      last_table_write_counter_ = column_write_counter_;
      last_table_data_version_ = pager_->data_version();
      last_table_fast_row_epoch_ = fast_row_epoch_;
      last_table_payload_offset_ = hint.local_payload_offset;
      last_table_payload_size_ = hint.local_payload_size;
      last_table_has_payload_ = hint.has_local_payload;
      has_last_table_leaf_hint_ = true;
    }
  }

  void RefreshActiveWriteSession() noexcept {
    active_write_session_ = writer_ != nullptr ? writer_->TryActiveWriteSessionFast() : nullptr;
  }

  std::uint32_t column_cache_counter_ = 1U;
  std::uint32_t fast_row_epoch_ = 1U;
  std::uint32_t column_write_counter_ = 0;
  BtreeWriteSession* active_write_session_ = nullptr;
  std::uint64_t cursor_invalidation_epoch_ = 0U;
  std::vector<std::int64_t> rowid_list_;
  std::vector<SubroutineContinuation> subroutine_continuations_;
  std::size_t rowid_list_index_ = 0;
  bool rowid_list_positioned_ = false;
  bool execution_dirty_ = false;
  bool has_any_aux_capabilities_ = false;
  bool has_cold_rebind_state_ = false;
  bool last_execute_was_pure_fast_ = false;
  PageNumber last_table_root_{};
  PageNumber last_table_leaf_{};
  std::size_t last_table_cell_index_ = 0;
  std::int64_t last_table_rowid_ = 0;
  std::uint32_t last_table_write_counter_ = 0;
  std::uint32_t last_table_fast_row_epoch_ = 0;
  std::uint64_t last_table_data_version_ = 0;
  std::uint32_t last_table_payload_offset_ = 0;
  std::uint32_t last_table_payload_size_ = 0;
  bool last_table_has_payload_ = false;
  bool has_last_table_leaf_hint_ = false;
  const Pager* last_validated_pager_ = nullptr;
  const TemporaryStorageFactory* last_validated_temp_ = nullptr;
  std::size_t cached_geom_page_size_ = 0;
  std::size_t cached_geom_usable_size_ = 0;
  BtreePageGeometry cached_geom_ = BtreePageGeometry::Default4096();
  std::optional<Error> pending_fast_error_{};
  std::vector<VmAttachedDatabase> extra_databases_{};
  std::optional<TableBtreeCursor> recycled_table_cursor_{};
  std::optional<IndexBtreeCursor> recycled_index_cursor_{};
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SRC_VM_VM_INTERNAL_HPP_
