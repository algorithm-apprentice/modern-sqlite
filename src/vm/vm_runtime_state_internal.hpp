#ifndef MODERN_SQLITE_SRC_VM_VM_RUNTIME_STATE_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_VM_VM_RUNTIME_STATE_INTERNAL_HPP_

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "../runtime/like_match.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "vm_hash_group.hpp"
#include "vm_hash_join.hpp"
#include "vm_value_ops_internal.hpp"

namespace modern_sqlite::vm_detail {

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
  std::uint32_t min_write_bb = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t max_write_pc = 0U;
  std::uint32_t max_non_def_bb_write_pc = 0U;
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
    deferred_peek_key_count = 0;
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
  std::uint8_t deferred_peek_key_count = 0;
  std::uint16_t deferred_peek_key_first = 0;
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
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "ANALYZE change boundary is invalid"));
    }
    if (rows == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "ANALYZE row count is exhausted"));
    }
    if (rows != 0U) {
      for (std::size_t field = first_changed; field < distinct_less.size(); ++field) {
        if (distinct_less[field] == std::numeric_limits<std::uint64_t>::max()) {
          return std::unexpected(
              Error::Create(ErrorCode::TooLarge, "ANALYZE distinct count is exhausted"));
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
            Error::Create(ErrorCode::TooLarge, "ANALYZE stat text exceeds the VM limit"));
      }
    } else if (maximum_bytes < kMaximumStat1NumberBytes ||
               key_count + 1U > maximum_bytes / kMaximumStat1NumberBytes) {
      return std::unexpected(
          Error::Create(ErrorCode::TooLarge, "ANALYZE stat text exceeds the VM limit"));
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
          return std::unexpected(
              Error::Create(ErrorCode::TooLarge, "ANALYZE normalization overflow"));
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
    return std::unexpected(
        Error::Create(ErrorCode::Corruption, "ANALYZE index row has too few fields"));
  }
  std::size_t first_changed = first_row ? 0U : previous.size();
  RecordCursor current = record.cursor();
  for (std::size_t field = 0; field < previous.size(); ++field) {
    const auto value = current.Next();
    if (!value.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Corruption, "ANALYZE index field is missing"));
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

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_RUNTIME_STATE_INTERNAL_HPP_
