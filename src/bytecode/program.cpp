#include "modern_sqlite/bytecode/program_pool.hpp"
#include "program_internal.hpp"

namespace modern_sqlite {
namespace {

using bytecode_detail::AddArrayBytes;
using bytecode_detail::AnalyzeProgram;
using bytecode_detail::CheckCounts;
using bytecode_detail::CheckDescriptors;
using bytecode_detail::CheckedAdd;
using bytecode_detail::CheckedMultiply;
using bytecode_detail::CheckExecutionMetadata;
using bytecode_detail::CheckInstructions;
using bytecode_detail::CheckResultColumnsTextAndMetadata;
using bytecode_detail::CheckTextAndMetadata;
using bytecode_detail::CloneProgramInput;
using bytecode_detail::ComputeOwnedBytes;
using bytecode_detail::ComputeOwnedBytesSummary;
using bytecode_detail::CoroutineContains;
using bytecode_detail::DynamicValueBytes;
using bytecode_detail::ErrorAt;
using bytecode_detail::IsCoroutineRegion;
using bytecode_detail::IsEphemeralCursor;
using bytecode_detail::IsValid;
using bytecode_detail::IsValidText;
using bytecode_detail::MakeProgramError;
using bytecode_detail::NormalizeRequiresDatabaseSnapshot;
using bytecode_detail::OwnedByteMeasure;
using bytecode_detail::OwnedBytesSummary;
using bytecode_detail::ProgramAnalysis;
using bytecode_detail::ReserveBuilderAppend;
using bytecode_detail::TryVerifyAndAnalyzeSingleScopeFast;

[[nodiscard]] std::size_t CursorOwnedBytes(const ReadCursorDescriptor& cursor) noexcept {
  std::size_t result = sizeof(ReadCursorDescriptor);
  std::size_t fields = 0;
  std::size_t index_columns = 0;
  if (!CheckedMultiply(cursor.fields.size(), sizeof(CursorFieldSource), &fields) ||
      !CheckedMultiply(cursor.index_columns.size(), sizeof(IndexColumnMetadata), &index_columns) ||
      !CheckedAdd(fields, &result) || !CheckedAdd(index_columns, &result)) {
    return std::numeric_limits<std::size_t>::max();
  }
  return result;
}

[[nodiscard]] std::size_t CursorOwnedBytes(const WriteCursorDescriptor& cursor) noexcept {
  std::size_t result = sizeof(WriteCursorDescriptor);
  std::size_t columns = 0;
  std::size_t index_columns = 0;
  if (!CheckedMultiply(cursor.columns.size(), sizeof(WriteColumnDescriptor), &columns) ||
      !CheckedMultiply(cursor.index_columns.size(), sizeof(IndexColumnMetadata), &index_columns) ||
      !CheckedAdd(columns, &result) || !CheckedAdd(index_columns, &result)) {
    return std::numeric_limits<std::size_t>::max();
  }
  return result;
}

[[nodiscard]] std::size_t OrderingOwnedBytes(const OrderingRecordDescriptor& descriptor) noexcept {
  std::size_t result = sizeof(OrderingRecordDescriptor);
  std::size_t columns = 0;
  if (!CheckedMultiply(descriptor.key_columns.size(), sizeof(OrderingColumnMetadata), &columns) ||
      !CheckedAdd(columns, &result)) {
    return std::numeric_limits<std::size_t>::max();
  }
  return result;
}

[[nodiscard]] std::size_t HashGroupOwnedBytes(const HashGroupDescriptor& descriptor) noexcept {
  std::size_t result = sizeof(HashGroupDescriptor);
  if (!AddArrayBytes<OrderingColumnMetadata>(descriptor.key_columns.size(), &result) ||
      !AddArrayBytes<AggregateDescriptor>(descriptor.aggregates.size(), &result) ||
      !AddArrayBytes<std::uint8_t>(descriptor.aggregate_has_filter.size(), &result)) {
    return std::numeric_limits<std::size_t>::max();
  }
  return result;
}

[[nodiscard]] std::size_t HashJoinOwnedBytes(const HashJoinDescriptor& descriptor) noexcept {
  std::size_t result = sizeof(HashJoinDescriptor);
  if (!AddArrayBytes<OrderingColumnMetadata>(descriptor.key_columns.size(), &result) ||
      !AddArrayBytes<std::uint8_t>(descriptor.key_reject_null.size(), &result)) {
    return std::numeric_limits<std::size_t>::max();
  }
  return result;
}

[[nodiscard]] std::size_t RecordComparisonOwnedBytes(
    const RecordComparisonDescriptor& descriptor) noexcept {
  std::size_t result = sizeof(RecordComparisonDescriptor);
  if (!AddArrayBytes<RecordComparisonColumnMetadata>(descriptor.key_columns.size(), &result)) {
    return std::numeric_limits<std::size_t>::max();
  }
  return result;
}

[[nodiscard]] std::size_t ColumnOwnedBytes(const ResultColumnMetadata& column) {
  std::size_t result = sizeof(ResultColumnMetadata);
  const auto opt_size = [](const std::optional<std::string>& opt) noexcept -> std::size_t {
    return opt.has_value() ? opt->size() : 0U;
  };
  if (!CheckedAdd(column.name.size(), &result) ||
      !CheckedAdd(opt_size(column.declared_type), &result) ||
      !CheckedAdd(opt_size(column.database_name), &result) ||
      !CheckedAdd(opt_size(column.table_name), &result) ||
      !CheckedAdd(opt_size(column.origin_name), &result)) {
    return std::numeric_limits<std::size_t>::max();
  }
  return result;
}

}  // namespace

namespace {

[[nodiscard]] ProgramResult<ProgramAnalysis> VerifyProgramAnalysis(const ProgramInput& input,
                                                                   ProgramLimits limits) {
  if (auto checked = CheckCounts(input, limits); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckExecutionMetadata(input); !checked) {
    return std::unexpected(checked.error());
  }
  auto owned_bytes = ComputeOwnedBytes(input, limits, OwnedByteMeasure::RetainedCapacity);
  if (!owned_bytes) {
    return std::unexpected(owned_bytes.error());
  }
  if (auto checked = CheckTextAndMetadata(input); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckDescriptors(input); !checked) {
    return std::unexpected(checked.error());
  }
  ProgramAnalysis fast{};
  if (TryVerifyAndAnalyzeSingleScopeFast(input, limits, *owned_bytes, fast)) {
    return fast;
  }
  static constexpr std::size_t kInlineMergeTargetWords = 16U;
  std::array<std::uint64_t, kInlineMergeTargetWords> merge_targets_buf{};
  const std::size_t target_words =
      bytecode_detail::CeilingDivide(input.instructions.size(), bytecode_detail::kBitsPerWord);
  const std::span<std::uint64_t> merge_targets =
      target_words <= kInlineMergeTargetWords
          ? std::span<std::uint64_t>{merge_targets_buf}.first(target_words)
          : std::span<std::uint64_t>{};
  bool has_rowid_list = false;
  if (auto checked = CheckInstructions(input, std::nullopt, merge_targets, &has_rowid_list);
      !checked) {
    return std::unexpected(checked.error());
  }
  return AnalyzeProgram(input, limits, *owned_bytes, merge_targets, has_rowid_list);
}

}  // namespace

ProgramResult<ProgramVerificationMetrics> VerifyProgram(const ProgramInput& input,
                                                        ProgramLimits limits) {
  auto analysis = VerifyProgramAnalysis(input, limits);
  if (!analysis.has_value()) {
    return std::unexpected(analysis.error());
  }
  return analysis->metrics;
}

ProgramResult<BytecodeProgram> BytecodeProgram::Create(const ProgramInput& input,
                                                       ProgramLimits limits) {
  if (auto checked = CheckCounts(input, limits); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckExecutionMetadata(input); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto owned_bytes = ComputeOwnedBytes(input, limits, OwnedByteMeasure::LogicalSize);
      !owned_bytes) {
    return std::unexpected(owned_bytes.error());
  }
  if (auto checked = CheckTextAndMetadata(input); !checked) {
    return std::unexpected(checked.error());
  }
  bool uses_extra_databases = false;
  if (auto checked = CheckDescriptors(input, &uses_extra_databases); !checked) {
    return std::unexpected(checked.error());
  }
  static constexpr std::size_t kInlineMergeTargetWords = 16U;
  std::array<std::uint64_t, kInlineMergeTargetWords> merge_targets_buf{};
  const std::size_t target_words =
      bytecode_detail::CeilingDivide(input.instructions.size(), bytecode_detail::kBitsPerWord);
  const std::span<std::uint64_t> merge_targets =
      target_words <= kInlineMergeTargetWords
          ? std::span<std::uint64_t>{merge_targets_buf}.first(target_words)
          : std::span<std::uint64_t>{};
  bool has_rowid_list = false;
  if (auto checked = CheckInstructions(input, std::nullopt, merge_targets, &has_rowid_list);
      !checked) {
    return std::unexpected(checked.error());
  }

  ProgramInput canonical = CloneProgramInput(input);
  auto owned_bytes = ComputeOwnedBytes(canonical, limits, OwnedByteMeasure::RetainedCapacity);
  if (!owned_bytes) {
    return std::unexpected(owned_bytes.error());
  }
  auto verified = AnalyzeProgram(canonical, limits, *owned_bytes, merge_targets, has_rowid_list);
  if (!verified) {
    return std::unexpected(verified.error());
  }
  verified->execution_summary.uses_extra_databases = uses_extra_databases;
  return BytecodeProgram(std::move(canonical), verified->metrics,
                         std::move(verified->relation_borrowers),
                         std::move(verified->coroutine_ownership), verified->execution_summary);
}

ProgramResult<BytecodeProgram> BytecodeProgram::Create(ProgramInput&& input, ProgramLimits limits) {
  if (auto checked = CheckCounts(input, limits); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckExecutionMetadata(input); !checked) {
    return std::unexpected(checked.error());
  }
  const OwnedBytesSummary owned = ComputeOwnedBytesSummary(input, limits);
  if (!owned.logical_ok) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto checked = CheckTextAndMetadata(input); !checked) {
    return std::unexpected(checked.error());
  }
  bool uses_extra_databases = false;
  if (auto checked = CheckDescriptors(input, &uses_extra_databases); !checked) {
    return std::unexpected(checked.error());
  }
  if (owned.retained_ok) {
    ProgramAnalysis fast{};
    if (TryVerifyAndAnalyzeSingleScopeFast(input, limits, owned.retained, fast)) {
      fast.execution_summary.max_constant_bytes = owned.max_constant_bytes;
      fast.execution_summary.has_max_constant_bytes = owned.has_max_constant_bytes;
      fast.execution_summary.uses_extra_databases = uses_extra_databases;
      NormalizeRequiresDatabaseSnapshot(input);
      return BytecodeProgram(std::move(input), fast.metrics, std::move(fast.relation_borrowers),
                             std::move(fast.coroutine_ownership), fast.execution_summary);
    }
  }
  static constexpr std::size_t kInlineMergeTargetWords = 16U;
  std::array<std::uint64_t, kInlineMergeTargetWords> merge_targets_buf{};
  const std::size_t target_words =
      bytecode_detail::CeilingDivide(input.instructions.size(), bytecode_detail::kBitsPerWord);
  const std::span<std::uint64_t> merge_targets =
      target_words <= kInlineMergeTargetWords
          ? std::span<std::uint64_t>{merge_targets_buf}.first(target_words)
          : std::span<std::uint64_t>{};
  bool has_rowid_list = false;
  if (auto checked = CheckInstructions(input, std::nullopt, merge_targets, &has_rowid_list);
      !checked) {
    return std::unexpected(checked.error());
  }
  if (!owned.retained_ok) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }

  NormalizeRequiresDatabaseSnapshot(input);
  auto verified = AnalyzeProgram(input, limits, owned.retained, merge_targets, has_rowid_list);
  if (!verified) {
    return std::unexpected(verified.error());
  }
  verified->execution_summary.max_constant_bytes = owned.max_constant_bytes;
  verified->execution_summary.has_max_constant_bytes = owned.has_max_constant_bytes;
  verified->execution_summary.uses_extra_databases = uses_extra_databases;
  return BytecodeProgram(std::move(input), verified->metrics,
                         std::move(verified->relation_borrowers),
                         std::move(verified->coroutine_ownership), verified->execution_summary);
}

namespace bytecode_detail {

ProgramResult<void> VerifyBuilderInput(ProgramInput& input, ProgramLimits limits,
                                       ProgramAnalysis& out,
                                       std::span<const std::size_t> bound_label_addresses,
                                       bool has_bound_label_addresses) {
  OwnedBytesSummary owned{};
  bool uses_extra_databases = false;
  if (TryVerifySimpleReadBuilderFrontDoor(input, limits, owned, uses_extra_databases)) [[likely]] {
    if (TryVerifyAndAnalyzeSingleScopeFast(input, limits, owned.retained, out,
                                           bound_label_addresses, has_bound_label_addresses))
        [[likely]] {
      out.execution_summary.max_constant_bytes = owned.max_constant_bytes;
      out.execution_summary.has_max_constant_bytes = owned.has_max_constant_bytes;
      out.execution_summary.uses_extra_databases = uses_extra_databases;
      NormalizeRequiresDatabaseSnapshot(input);
      return {};
    }
  } else {
    if (auto checked = CheckCounts(input, limits); !checked) {
      return std::unexpected(checked.error());
    }
    if (auto checked = CheckExecutionMetadata(input); !checked) {
      return std::unexpected(checked.error());
    }
    const auto shrink_vec = []<typename T>(std::vector<T>& vec) {
      if (vec.capacity() > vec.size()) {
        std::vector<T> exact;
        exact.reserve(vec.size());
        exact.insert(exact.end(), std::make_move_iterator(vec.begin()),
                     std::make_move_iterator(vec.end()));
        vec = std::move(exact);
      }
    };
    if (!input.coroutines.empty()) {
      shrink_vec(input.instructions);
      shrink_vec(input.constants);
      shrink_vec(input.symbols);
      shrink_vec(input.cursors);
      shrink_vec(input.write_cursors);
    }
    owned = ComputeOwnedBytesSummary(input, limits);
    if (!owned.logical_ok) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
    if (!owned.retained_ok) {
      shrink_vec(input.instructions);
      shrink_vec(input.constants);
      shrink_vec(input.symbols);
      shrink_vec(input.cursors);
      for (ReadCursorDescriptor& cur : input.cursors) {
        shrink_vec(cur.fields);
        shrink_vec(cur.index_columns);
      }
      shrink_vec(input.write_cursors);
      shrink_vec(input.sorters);
      shrink_vec(input.top_ns);
      shrink_vec(input.hash_groups);
      shrink_vec(input.hash_joins);
      shrink_vec(input.relations);
      shrink_vec(input.record_comparisons);
      shrink_vec(input.result_columns);
      shrink_vec(input.aggregates);
      shrink_vec(input.windows);
      shrink_vec(input.conflict_deletes);
      shrink_vec(input.subroutines);
      shrink_vec(input.coroutines);
      owned = ComputeOwnedBytesSummary(input, limits);
    }
    // ProgramBuilder::AddSymbol already validated every symbol via IsValidText.
    if (auto checked = CheckResultColumnsTextAndMetadata(input); !checked) {
      return std::unexpected(checked.error());
    }
    if (auto checked = CheckDescriptors(input, &uses_extra_databases); !checked) {
      return std::unexpected(checked.error());
    }
    if (owned.retained_ok) {
      if (TryVerifyAndAnalyzeSingleScopeFast(input, limits, owned.retained, out,
                                             bound_label_addresses, has_bound_label_addresses))
          [[likely]] {
        out.execution_summary.max_constant_bytes = owned.max_constant_bytes;
        out.execution_summary.has_max_constant_bytes = owned.has_max_constant_bytes;
        out.execution_summary.uses_extra_databases = uses_extra_databases;
        NormalizeRequiresDatabaseSnapshot(input);
        return {};
      }
    }
  }
  static constexpr std::size_t kInlineMergeTargetWords = 16U;
  std::array<std::uint64_t, kInlineMergeTargetWords> merge_targets_buf{};
  const std::size_t target_words =
      bytecode_detail::CeilingDivide(input.instructions.size(), bytecode_detail::kBitsPerWord);
  const std::span<std::uint64_t> merge_targets =
      target_words <= kInlineMergeTargetWords
          ? std::span<std::uint64_t>{merge_targets_buf}.first(target_words)
          : std::span<std::uint64_t>{};
  bool has_rowid_list = false;
  if (auto checked = CheckInstructions(input, std::nullopt, merge_targets, &has_rowid_list);
      !checked) {
    return std::unexpected(checked.error());
  }
  if (!owned.retained_ok) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }

  NormalizeRequiresDatabaseSnapshot(input);
  auto analyzed = AnalyzeProgram(input, limits, owned.retained, merge_targets, has_rowid_list);
  if (!analyzed.has_value()) {
    return std::unexpected(analyzed.error());
  }
  out = std::move(*analyzed);
  out.execution_summary.max_constant_bytes = owned.max_constant_bytes;
  out.execution_summary.has_max_constant_bytes = owned.has_max_constant_bytes;
  out.execution_summary.uses_extra_databases = uses_extra_databases;
  return {};
}

}  // namespace bytecode_detail

ProgramResult<BytecodeProgram> BytecodeProgram::CreateFromBuilder(
    ProgramInput&& input, ProgramLimits limits, bool reserved_instruction_capacity) {
  (void)reserved_instruction_capacity;
  bytecode_detail::ProgramAnalysis verified{};
  if (auto status = bytecode_detail::VerifyBuilderInput(input, limits, verified); !status) {
    return std::unexpected(status.error());
  }
  return BytecodeProgram(std::move(input), verified.metrics, std::move(verified.relation_borrowers),
                         std::move(verified.coroutine_ownership), verified.execution_summary);
}

ProgramResult<std::shared_ptr<BytecodeProgram>> BytecodeProgram::CreateSharedFromBuilder(
    ProgramInput&& input, ProgramLimits limits, bool reserved_instruction_capacity) {
  (void)reserved_instruction_capacity;
  bytecode_detail::ProgramAnalysis verified{};
  if (auto status = bytecode_detail::VerifyBuilderInput(input, limits, verified); !status) {
    return std::unexpected(status.error());
  }
  return std::make_shared<BytecodeProgram>(
      ConstructTag{}, std::move(input), verified.metrics, std::move(verified.relation_borrowers),
      std::move(verified.coroutine_ownership), verified.execution_summary);
}

bool BytecodeProgram::writes_main_database() const noexcept {
  if (input_.transaction_access != ProgramTransactionAccess::Write) {
    return false;
  }
  return !execution_summary_.uses_extra_databases || writes_database(0U);
}

bool BytecodeProgram::writes_database(std::uint16_t database_index) const noexcept {
  if (input_.transaction_access != ProgramTransactionAccess::Write) {
    return false;
  }
  for (const WriteCursorDescriptor& wc : input_.write_cursors) {
    if (wc.database_index == database_index) {
      return true;
    }
  }
  for (const Instruction& inst : input_.instructions) {
    if (const auto* mut = std::get_if<OpenMutationCursorInstruction>(&inst); mut != nullptr) {
      if (input_.cursors[mut->cursor.value()].database_index == database_index) {
        return true;
      }
    } else if (const auto* init = std::get_if<EnsureDatabaseInitializedInstruction>(&inst);
               init != nullptr) {
      if (init->database_index == database_index) {
        return true;
      }
    } else if (const auto* ct = std::get_if<CreateTableRootInstruction>(&inst); ct != nullptr) {
      if (ct->database_index == database_index) {
        return true;
      }
    } else if (const auto* ci = std::get_if<CreateIndexRootInstruction>(&inst); ci != nullptr) {
      if (ci->database_index == database_index) {
        return true;
      }
    } else if (const auto* inc = std::get_if<IncrementSchemaCookieInstruction>(&inst);
               inc != nullptr) {
      if (inc->database_index == database_index) {
        return true;
      }
    }
  }
  return false;
}

std::optional<std::uint16_t> BytecodeProgram::extra_write_database_index() const noexcept {
  if (input_.transaction_access != ProgramTransactionAccess::Write) {
    return std::nullopt;
  }
  for (const WriteCursorDescriptor& wc : input_.write_cursors) {
    if (wc.database_index != 0U) {
      return wc.database_index;
    }
  }
  for (const Instruction& inst : input_.instructions) {
    if (const auto* mut = std::get_if<OpenMutationCursorInstruction>(&inst); mut != nullptr) {
      const std::uint16_t idx = input_.cursors[mut->cursor.value()].database_index;
      if (idx != 0U) {
        return idx;
      }
    } else if (const auto* init = std::get_if<EnsureDatabaseInitializedInstruction>(&inst);
               init != nullptr && init->database_index != 0U) {
      return init->database_index;
    } else if (const auto* ct = std::get_if<CreateTableRootInstruction>(&inst);
               ct != nullptr && ct->database_index != 0U) {
      return ct->database_index;
    } else if (const auto* ci = std::get_if<CreateIndexRootInstruction>(&inst);
               ci != nullptr && ci->database_index != 0U) {
      return ci->database_index;
    } else if (const auto* inc = std::get_if<IncrementSchemaCookieInstruction>(&inst);
               inc != nullptr && inc->database_index != 0U) {
      return inc->database_index;
    }
  }
  return std::nullopt;
}

const SqlValue& BytecodeProgram::constant(ConstantId id) const noexcept {
  return input_.constants[id.value()];
}
std::string_view BytecodeProgram::symbol(SymbolId id) const noexcept {
  return input_.symbols[id.value()];
}
const ReadCursorDescriptor& BytecodeProgram::cursor(CursorId id) const noexcept {
  return input_.cursors[id.value()];
}
const WriteCursorDescriptor& BytecodeProgram::write_cursor(WriteCursorId id) const noexcept {
  return input_.write_cursors[id.value()];
}
const OrderingRecordDescriptor& BytecodeProgram::sorter(SorterId id) const noexcept {
  return input_.sorters[id.value()];
}
const OrderingRecordDescriptor& BytecodeProgram::top_n(TopNId id) const noexcept {
  return input_.top_ns[id.value()];
}
const HashGroupDescriptor& BytecodeProgram::hash_group(HashGroupId id) const noexcept {
  return input_.hash_groups[id.value()];
}
const HashJoinDescriptor& BytecodeProgram::hash_join(HashJoinId id) const noexcept {
  return input_.hash_joins[id.value()];
}
const OrderingRecordDescriptor& BytecodeProgram::relation(RelationId id) const noexcept {
  return input_.relations[id.value()];
}
const RecordComparisonDescriptor& BytecodeProgram::record_comparison(
    RecordComparisonId id) const noexcept {
  return input_.record_comparisons[id.value()];
}
const AggregateDescriptor& BytecodeProgram::aggregate(AggregateId id) const noexcept {
  return input_.aggregates[id.value()];
}
const WindowDescriptor& BytecodeProgram::window(WindowId id) const noexcept {
  return input_.windows[id.value()];
}
const ConflictDeleteDescriptor& BytecodeProgram::conflict_delete(
    ConflictDeleteId id) const noexcept {
  return input_.conflict_deletes[id.value()];
}
const SubroutineDescriptor& BytecodeProgram::subroutine(SubroutineId id) const noexcept {
  return input_.subroutines[id.value()];
}
const CoroutineDescriptor& BytecodeProgram::coroutine(CoroutineId id) const noexcept {
  return input_.coroutines[id.value()];
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner_at(std::size_t offset) const noexcept {
  if (coroutine_ownership_.empty()) {
    return std::nullopt;
  }
  const auto owner = coroutine_ownership_[offset];
  if (!owner.has_value() || !IsCoroutineRegion(input_, *owner)) {
    return std::nullopt;
  }
  return CoroutineId{static_cast<std::uint32_t>(*owner - input_.subroutines.size())};
}

std::optional<CoroutineId> BytecodeProgram::coroutine_parent(CoroutineId id) const noexcept {
  return coroutine_owner_at(id.value());
}

bool BytecodeProgram::coroutine_contains(CoroutineId parent, CoroutineId child) const noexcept {
  return CoroutineContains(input_, coroutine_ownership_, parent, child);
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner(CursorId id) const noexcept {
  return coroutine_owner_at(input_.coroutines.size() + id.value());
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner(SorterId id) const noexcept {
  return coroutine_owner_at(input_.coroutines.size() + input_.cursors.size() +
                            input_.write_cursors.size() + id.value());
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner(TopNId id) const noexcept {
  return coroutine_owner_at(input_.coroutines.size() + input_.cursors.size() +
                            input_.write_cursors.size() + input_.sorters.size() + id.value());
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner(HashGroupId id) const noexcept {
  return coroutine_owner_at(input_.coroutines.size() + input_.cursors.size() +
                            input_.write_cursors.size() + input_.sorters.size() +
                            input_.top_ns.size() + id.value());
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner(HashJoinId id) const noexcept {
  return coroutine_owner_at(input_.coroutines.size() + input_.cursors.size() +
                            input_.write_cursors.size() + input_.sorters.size() +
                            input_.top_ns.size() + input_.hash_groups.size() + id.value());
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner(RelationId id) const noexcept {
  return coroutine_owner_at(input_.coroutines.size() + input_.cursors.size() +
                            input_.write_cursors.size() + input_.sorters.size() +
                            input_.top_ns.size() + input_.hash_groups.size() +
                            input_.hash_joins.size() + id.value());
}

std::optional<CoroutineId> BytecodeProgram::coroutine_owner(AggregateId id) const noexcept {
  return coroutine_owner_at(input_.coroutines.size() + input_.cursors.size() +
                            input_.write_cursors.size() + input_.sorters.size() +
                            input_.top_ns.size() + input_.hash_groups.size() +
                            input_.hash_joins.size() + input_.relations.size() + id.value());
}

struct ProgramBuilder::ColdState final {
  struct PendingSubroutine {
    Label entry;
    Label last;
    SubroutineKind kind;
  };
  struct PendingCoroutine {
    Label entry;
    Label last;
    RegisterId first_output;
    std::uint32_t output_count;
    CoroutineKind kind;
  };
  std::vector<LabelPatch> label_patches_{};
  std::vector<std::size_t> label_addresses_{};
  std::vector<PendingSubroutine> subroutine_regions_{};
  std::vector<PendingCoroutine> coroutine_regions_{};
};

ProgramBuilder::ColdState& ProgramBuilder::EnsureColdState() {
  if (cold_ == nullptr) {
    cold_ = std::make_unique<ColdState>();
  }
  return *cold_;
}

ProgramBuilder::~ProgramBuilder() noexcept = default;

void ProgramBuilder::RefreshFastInsnRemaining() noexcept {
  if (owner_ == 0U || input_ == nullptr) {
    fast_insn_remaining_ = 0U;
    return;
  }
  const std::size_t size = input_->instructions.size();
  const std::size_t max_count = std::min({
      input_->instructions.capacity(),
      limits_.maximum_instructions,
      std::size_t{std::numeric_limits<std::uint32_t>::max()},
  });
  if (size >= max_count || owned_bytes_ > limits_.maximum_owned_bytes) {
    fast_insn_remaining_ = 0U;
    return;
  }
  const std::size_t by_count = max_count - size;
  const std::size_t by_bytes = (limits_.maximum_owned_bytes - owned_bytes_) / sizeof(Instruction);
  fast_insn_remaining_ = std::min(by_count, by_bytes);
}

// NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
ProgramBuilder::ProgramBuilder(std::uint64_t owner, SchemaVersionRequirement schema_version,
                               ProgramResourceCounts resources, ProgramLimits limits,
                               std::shared_ptr<BytecodeProgram> borrowed_slot,
                               std::unique_ptr<ProgramInput> owned_input) noexcept
    : owner_(owner),
      limits_(limits),
      owned_input_(std::move(owned_input)),
      borrowed_slot_(std::move(borrowed_slot)) {
  if (borrowed_slot_ != nullptr) {
    input_ = &borrowed_slot_->input_;
  } else {
    input_ = owned_input_.get();
  }
  if (input_ != nullptr) {
    input_->schema_version = schema_version;
    input_->register_count = resources.registers;
    input_->parameter_count = resources.parameters;
  }
  RefreshFastInsnRemaining();
}

// NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
ProgramBuilder::ProgramBuilder(ProgramBuilder&& other) noexcept
    : owner_(std::exchange(other.owner_, 0)),
      limits_(other.limits_),
      owned_bytes_(std::exchange(other.owned_bytes_, 0)),
      fast_insn_remaining_(std::exchange(other.fast_insn_remaining_, 0U)),
      reserved_instruction_capacity_(std::exchange(other.reserved_instruction_capacity_, false)),
      owned_input_(std::move(other.owned_input_)),
      borrowed_slot_(std::move(other.borrowed_slot_)),
      label_patch_count_(std::exchange(other.label_patch_count_, 0U)),
      label_patches_on_heap_(std::exchange(other.label_patches_on_heap_, false)),
      label_address_count_(std::exchange(other.label_address_count_, 0U)),
      label_addresses_on_heap_(std::exchange(other.label_addresses_on_heap_, false)),
      peek_disqualified_mask_(std::exchange(other.peek_disqualified_mask_, 0U)),
      compare_collation_mask_(std::exchange(other.compare_collation_mask_, 0U)),
      compare_collation_overflow_(std::exchange(other.compare_collation_overflow_, false)),
      has_scalar_calls_(std::exchange(other.has_scalar_calls_, false)),
      cold_(std::move(other.cold_)) {
  if (borrowed_slot_ != nullptr) {
    input_ = &borrowed_slot_->input_;
  } else {
    input_ = owned_input_.get();
  }
  other.input_ = nullptr;
  if (!label_patches_on_heap_) {
    for (std::size_t i = 0; i < label_patch_count_; ++i) {
      inline_label_patches_[i] = other.inline_label_patches_[i];
    }
  }
  if (!label_addresses_on_heap_) {
    for (std::size_t i = 0; i < label_address_count_; ++i) {
      inline_label_addresses_[i] = other.inline_label_addresses_[i];
    }
  }
}

ProgramBuilder& ProgramBuilder::operator=(ProgramBuilder&& other) noexcept {
  if (this != &other) {
    owner_ = std::exchange(other.owner_, 0);
    limits_ = other.limits_;
    owned_bytes_ = std::exchange(other.owned_bytes_, 0);
    fast_insn_remaining_ = std::exchange(other.fast_insn_remaining_, 0U);
    reserved_instruction_capacity_ = std::exchange(other.reserved_instruction_capacity_, false);
    owned_input_ = std::move(other.owned_input_);
    borrowed_slot_ = std::move(other.borrowed_slot_);
    if (borrowed_slot_ != nullptr) {
      input_ = &borrowed_slot_->input_;
    } else {
      input_ = owned_input_.get();
    }
    other.input_ = nullptr;
    label_patch_count_ = std::exchange(other.label_patch_count_, 0U);
    label_patches_on_heap_ = std::exchange(other.label_patches_on_heap_, false);
    if (!label_patches_on_heap_) {
      for (std::size_t i = 0; i < label_patch_count_; ++i) {
        inline_label_patches_[i] = other.inline_label_patches_[i];
      }
    }
    label_address_count_ = std::exchange(other.label_address_count_, 0U);
    label_addresses_on_heap_ = std::exchange(other.label_addresses_on_heap_, false);
    if (!label_addresses_on_heap_) {
      for (std::size_t i = 0; i < label_address_count_; ++i) {
        inline_label_addresses_[i] = other.inline_label_addresses_[i];
      }
    }
    peek_disqualified_mask_ = std::exchange(other.peek_disqualified_mask_, 0U);
    compare_collation_mask_ = std::exchange(other.compare_collation_mask_, 0U);
    compare_collation_overflow_ = std::exchange(other.compare_collation_overflow_, false);
    has_scalar_calls_ = std::exchange(other.has_scalar_calls_, false);
    cold_ = std::move(other.cold_);
  }
  return *this;
}

void ProgramBuilder::ReserveLabelAddresses(std::size_t count) {
  if (!label_addresses_on_heap_) {
    if (count <= kInlineLabelAddresses) {
      return;
    }
    auto& addrs = EnsureColdState().label_addresses_;
    addrs.reserve(count);
    addrs.insert(
        addrs.end(), inline_label_addresses_.begin(),
        inline_label_addresses_.begin() + static_cast<std::ptrdiff_t>(label_address_count_));
    label_addresses_on_heap_ = true;
    return;
  }
  auto& addrs = EnsureColdState().label_addresses_;
  if (count > addrs.capacity()) {
    addrs.reserve(count);
  }
}

void ProgramBuilder::PushLabelAddress(std::size_t address) {
  if (!label_addresses_on_heap_ && label_address_count_ < kInlineLabelAddresses) {
    inline_label_addresses_[label_address_count_++] = address;
    return;
  }
  if (!label_addresses_on_heap_) {
    ReserveLabelAddresses(kInlineLabelAddresses * 2U);
  } else {
    ReserveBuilderAppend(EnsureColdState().label_addresses_);
  }
  auto& addrs = EnsureColdState().label_addresses_;
  addrs.push_back(address);
  label_address_count_ = addrs.size();
}

void ProgramBuilder::ReserveLabelPatches(std::size_t count) {
  if (!label_patches_on_heap_) {
    if (count <= kInlineLabelPatches) {
      return;
    }
    auto& patches = EnsureColdState().label_patches_;
    patches.reserve(count);
    patches.insert(patches.end(), inline_label_patches_.begin(),
                   inline_label_patches_.begin() + static_cast<std::ptrdiff_t>(label_patch_count_));
    label_patches_on_heap_ = true;
    return;
  }
  auto& patches = EnsureColdState().label_patches_;
  if (count > patches.capacity()) {
    patches.reserve(count);
  }
}

void ProgramBuilder::PushLabelPatch(LabelPatch patch) {
  if (!label_patches_on_heap_ && label_patch_count_ < kInlineLabelPatches) {
    inline_label_patches_[label_patch_count_++] = patch;
    return;
  }
  if (!label_patches_on_heap_) {
    ReserveLabelPatches(kInlineLabelPatches * 2U);
  } else {
    ReserveBuilderAppend(EnsureColdState().label_patches_);
  }
  auto& patches = EnsureColdState().label_patches_;
  patches.push_back(patch);
  label_patch_count_ = patches.size();
}

namespace {

[[nodiscard]] std::uint64_t AllocateBuilderOwner() noexcept {
  static std::atomic<std::uint64_t> next_epoch{1U};
  thread_local std::uint32_t local_epoch = 0U;
  thread_local std::uint32_t local_seq = 0U;
  if (local_seq == 0U) [[unlikely]] {
    const std::uint64_t epoch = next_epoch.fetch_add(1U, std::memory_order_relaxed);
    if (epoch == 0U || epoch > std::numeric_limits<std::uint32_t>::max()) {
      return 0U;
    }
    local_epoch = static_cast<std::uint32_t>(epoch);
    local_seq = 1U;
  }
  const std::uint64_t id =
      (static_cast<std::uint64_t>(local_epoch) << 32U) | static_cast<std::uint64_t>(local_seq);
  ++local_seq;
  return id;
}

}  // namespace

ProgramResult<ProgramBuilder> ProgramBuilder::Create(SchemaVersionRequirement schema_version,
                                                     ProgramResourceCounts resources,
                                                     ProgramLimits limits) {
  if (static_cast<std::size_t>(resources.registers) > limits.maximum_registers) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RegisterLimitExceeded));
  }
  if (static_cast<std::size_t>(resources.parameters) > limits.maximum_parameters) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ParameterLimitExceeded));
  }
  const std::uint64_t owner = AllocateBuilderOwner();
  if (owner == 0) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidLabel));
  }
  auto owned_input = std::make_unique<ProgramInput>();
  return ProgramBuilder(owner, schema_version, resources, limits, nullptr, std::move(owned_input));
}

ProgramResult<void> ProgramBuilder::EmplaceIntoWithSlot(
    std::optional<ProgramBuilder>& target, SchemaVersionRequirement schema_version,
    ProgramResourceCounts resources, ProgramLimits limits,
    std::shared_ptr<BytecodeProgram> borrowed_slot) {
  if (static_cast<std::size_t>(resources.registers) > limits.maximum_registers) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RegisterLimitExceeded));
  }
  if (static_cast<std::size_t>(resources.parameters) > limits.maximum_parameters) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ParameterLimitExceeded));
  }
  const std::uint64_t owner = AllocateBuilderOwner();
  if (owner == 0) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidLabel));
  }
  std::unique_ptr<ProgramInput> owned_input{};
  if (borrowed_slot == nullptr) {
    owned_input = std::make_unique<ProgramInput>();
  }
  target.emplace(ConstructTag{}, owner, schema_version, resources, limits, std::move(borrowed_slot),
                 std::move(owned_input));
  return {};
}

ProgramResult<void> ProgramBuilder::EmplaceInto(std::optional<ProgramBuilder>& target,
                                                SchemaVersionRequirement schema_version,
                                                ProgramResourceCounts resources,
                                                ProgramLimits limits) {
  return EmplaceIntoWithSlot(target, schema_version, resources, limits, nullptr);
}

ProgramResult<RegisterId> ProgramBuilder::AllocateRegisters(std::size_t count) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  const std::size_t limit =
      std::min(limits_.maximum_registers,
               static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()));
  if (count > limit - input_->register_count) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RegisterLimitExceeded));
  }
  const RegisterId first{input_->register_count};
  input_->register_count += static_cast<std::uint32_t>(count);
  return first;
}

ProgramResult<OnceId> ProgramBuilder::AddOnceSite() {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->once_site_count >= limits_.maximum_instructions ||
      input_->once_site_count == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  return OnceId{input_->once_site_count++};
}

ProgramResult<void> ProgramBuilder::ReserveOwnedBytes(std::size_t bytes) noexcept {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  if (bytes > limits_.maximum_owned_bytes - owned_bytes_) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  owned_bytes_ += bytes;
  const std::size_t by_bytes = (limits_.maximum_owned_bytes - owned_bytes_) / sizeof(Instruction);
  if (fast_insn_remaining_ > by_bytes) {
    fast_insn_remaining_ = by_bytes;
  }
  return {};
}

ProgramResult<ConstantId> ProgramBuilder::AddConstant(SqlValue value) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->constants.size() >= limits_.maximum_constants ||
      input_->constants.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ConstantLimitExceeded));
  }
  std::size_t bytes = sizeof(SqlValue);
  if (!CheckedAdd(DynamicValueBytes(value, OwnedByteMeasure::LogicalSize), &bytes)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->constants);
    input_->constants.push_back(std::move(value));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return ConstantId(static_cast<std::uint32_t>(input_->constants.size() - 1));
}

ProgramResult<SymbolId> ProgramBuilder::AddSymbol(std::string symbol) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->symbols.size() >= limits_.maximum_symbols ||
      input_->symbols.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::SymbolLimitExceeded));
  }
  if (!IsValidText(symbol, false)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidText));
  }
  std::size_t bytes = sizeof(std::string);
  if (!CheckedAdd(symbol.size(), &bytes)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->symbols);
    input_->symbols.push_back(std::move(symbol));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return SymbolId(static_cast<std::uint32_t>(input_->symbols.size() - 1));
}

ProgramResult<CursorId> ProgramBuilder::AddCursor(ReadCursorDescriptor cursor) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->cursors.size() >= limits_.maximum_cursors ||
      input_->cursors.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::CursorLimitExceeded));
  }
  const std::size_t bytes = CursorOwnedBytes(cursor);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->cursors);
    input_->cursors.push_back(std::move(cursor));
    input_->requires_database_snapshot |=
        (!IsEphemeralCursor(input_->cursors.back().storage) &&
         input_->cursors.back().storage != CursorStorageKind::VirtualTable);
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return CursorId(static_cast<std::uint32_t>(input_->cursors.size() - 1));
}

ProgramResult<WriteCursorId> ProgramBuilder::AddWriteCursor(WriteCursorDescriptor cursor) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->cursors.size() >= limits_.maximum_cursors ||
      input_->write_cursors.size() >= limits_.maximum_cursors - input_->cursors.size() ||
      input_->write_cursors.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::CursorLimitExceeded));
  }
  const std::size_t bytes = CursorOwnedBytes(cursor);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->write_cursors);
    input_->write_cursors.push_back(std::move(cursor));
    input_->requires_database_snapshot = true;
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return WriteCursorId(static_cast<std::uint32_t>(input_->write_cursors.size() - 1));
}

ProgramResult<SorterId> ProgramBuilder::AddSorter(OrderingRecordDescriptor sorter) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->sorters.size() >= limits_.maximum_sorters ||
      input_->sorters.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::SorterLimitExceeded));
  }
  const std::size_t bytes = OrderingOwnedBytes(sorter);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->sorters);
    input_->sorters.push_back(std::move(sorter));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return SorterId(static_cast<std::uint32_t>(input_->sorters.size() - 1U));
}

ProgramResult<TopNId> ProgramBuilder::AddTopN(OrderingRecordDescriptor top_n) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->top_ns.size() >= limits_.maximum_top_ns ||
      input_->top_ns.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::TopNLimitExceeded));
  }
  const std::size_t bytes = OrderingOwnedBytes(top_n);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->top_ns);
    input_->top_ns.push_back(std::move(top_n));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return TopNId(static_cast<std::uint32_t>(input_->top_ns.size() - 1U));
}

ProgramResult<HashGroupId> ProgramBuilder::AddHashGroup(HashGroupDescriptor hash_group) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->hash_groups.size() >= limits_.maximum_hash_groups ||
      input_->hash_groups.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::HashGroupLimitExceeded));
  }
  const std::size_t bytes = HashGroupOwnedBytes(hash_group);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->hash_groups);
    input_->hash_groups.push_back(std::move(hash_group));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return HashGroupId(static_cast<std::uint32_t>(input_->hash_groups.size() - 1U));
}

ProgramResult<HashJoinId> ProgramBuilder::AddHashJoin(HashJoinDescriptor hash_join) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->hash_joins.size() >= limits_.maximum_hash_joins ||
      input_->hash_joins.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::HashJoinLimitExceeded));
  }
  const std::size_t bytes = HashJoinOwnedBytes(hash_join);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->hash_joins);
    input_->hash_joins.push_back(std::move(hash_join));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return HashJoinId(static_cast<std::uint32_t>(input_->hash_joins.size() - 1U));
}

ProgramResult<RelationId> ProgramBuilder::AddRelation(OrderingRecordDescriptor relation) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->relations.size() >= limits_.maximum_relations ||
      input_->relations.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RelationLimitExceeded));
  }
  const std::size_t bytes = OrderingOwnedBytes(relation);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->relations);
    input_->relations.push_back(std::move(relation));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return RelationId(static_cast<std::uint32_t>(input_->relations.size() - 1U));
}

ProgramResult<RecordComparisonId> ProgramBuilder::AddRecordComparison(
    RecordComparisonDescriptor comparison) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->record_comparisons.size() >= limits_.maximum_record_comparisons ||
      input_->record_comparisons.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RecordComparisonLimitExceeded));
  }
  const std::size_t bytes = RecordComparisonOwnedBytes(comparison);
  if (bytes == std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->record_comparisons);
    input_->record_comparisons.push_back(std::move(comparison));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return RecordComparisonId(static_cast<std::uint32_t>(input_->record_comparisons.size() - 1U));
}

ProgramResult<AggregateId> ProgramBuilder::AddAggregate(AggregateDescriptor aggregate) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->aggregates.size() >= limits_.maximum_aggregates ||
      input_->aggregates.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AggregateLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(AggregateDescriptor)); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->aggregates);
    input_->aggregates.push_back(aggregate);
  } catch (...) {
    owned_bytes_ -= sizeof(AggregateDescriptor);
    throw;
  }
  return AggregateId(static_cast<std::uint32_t>(input_->aggregates.size() - 1U));
}

ProgramResult<WindowId> ProgramBuilder::AddWindow(WindowDescriptor window) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->windows.size() >= limits_.maximum_aggregates ||
      input_->windows.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AggregateLimitExceeded));
  }
  std::size_t bytes = sizeof(WindowDescriptor);
  if (!AddArrayBytes<WindowInvocationDescriptor>(window.invocations.size(), &bytes)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const WindowInvocationDescriptor& inv : window.invocations) {
    if (!AddArrayBytes<WindowColumnKeyDescriptor>(inv.partition_by.size(), &bytes) ||
        !AddArrayBytes<WindowColumnKeyDescriptor>(inv.order_by.size(), &bytes) ||
        !AddArrayBytes<std::uint32_t>(inv.argument_fields.size(), &bytes)) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->windows);
    input_->windows.push_back(std::move(window));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return WindowId(static_cast<std::uint32_t>(input_->windows.size() - 1U));
}

ProgramResult<ConflictDeleteId> ProgramBuilder::AddConflictDelete(
    ConflictDeleteDescriptor descriptor) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->conflict_deletes.size() >= limits_.maximum_cursors ||
      input_->conflict_deletes.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::CursorLimitExceeded));
  }
  std::size_t bytes = sizeof(ConflictDeleteDescriptor);
  if (!AddArrayBytes<std::optional<ConstantId>>(descriptor.missing_column_constants.size(),
                                                &bytes) ||
      !AddArrayBytes<ConflictDeleteIndexEntry>(descriptor.indexes.size(), &bytes)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  for (const ConflictDeleteIndexEntry& entry : descriptor.indexes) {
    if (!AddArrayBytes<std::optional<std::uint32_t>>(entry.term_columns.size(), &bytes)) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }
  if (auto reserved = ReserveOwnedBytes(bytes); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_->conflict_deletes);
    input_->conflict_deletes.push_back(std::move(descriptor));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return ConflictDeleteId(static_cast<std::uint32_t>(input_->conflict_deletes.size() - 1U));
}

ProgramResult<SubroutineId> ProgramBuilder::AddSubroutine(Label entry, Label last,
                                                          SubroutineKind kind) {
  if (auto checked = CheckLabel(entry); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckLabel(last); !checked) {
    return std::unexpected(checked.error());
  }
  if (!IsValid(kind)) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidEnumValue));
  }
  auto& sub_regions = EnsureColdState().subroutine_regions_;
  if (sub_regions.size() >= limits_.maximum_instructions ||
      sub_regions.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(SubroutineDescriptor)); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(sub_regions);
    sub_regions.push_back(ColdState::PendingSubroutine{.entry = entry, .last = last, .kind = kind});
  } catch (...) {
    owned_bytes_ -= sizeof(SubroutineDescriptor);
    throw;
  }
  return SubroutineId(static_cast<std::uint32_t>(sub_regions.size() - 1U));
}

ProgramResult<CoroutineId> ProgramBuilder::AddCoroutine(Label entry, Label last,
                                                        RegisterId first_output,
                                                        std::uint32_t output_count,
                                                        CoroutineKind kind) {
  if (auto checked = CheckLabel(entry); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckLabel(last); !checked) {
    return std::unexpected(checked.error());
  }
  if (kind != CoroutineKind::Value && kind != CoroutineKind::Read) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidEnumValue));
  }
  auto& coro_regions = EnsureColdState().coroutine_regions_;
  if (coro_regions.size() >= limits_.maximum_instructions ||
      coro_regions.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  if (first_output.value() > input_->register_count ||
      output_count > input_->register_count - first_output.value()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidCoroutineDescriptor));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(CoroutineDescriptor)); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(coro_regions);
    coro_regions.push_back(ColdState::PendingCoroutine{.entry = entry,
                                                       .last = last,
                                                       .first_output = first_output,
                                                       .output_count = output_count,
                                                       .kind = kind});
  } catch (...) {
    owned_bytes_ -= sizeof(CoroutineDescriptor);
    throw;
  }
  return CoroutineId(static_cast<std::uint32_t>(coro_regions.size() - 1U));
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitResumeCoroutine(
    CoroutineId coroutine, Label exhausted_target, std::optional<RegisterId> first_destination) {
  return AppendPatched(
      ResumeCoroutineInstruction{
          .coroutine = coroutine,
          .exhausted_target = InstructionAddress{0},
          .first_destination = first_destination,
      },
      exhausted_target);
}

ProgramResult<void> ProgramBuilder::SetExecutionMetadata(
    ProgramStatementKind statement_kind, ProgramTransactionAccess transaction_access,
    ProgramRollbackMode rollback_mode, MutationResultMetadata mutation_result,
    ProgramWriteEffects write_effects) {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  input_->statement_kind = statement_kind;
  input_->transaction_access = transaction_access;
  input_->rollback_mode = rollback_mode;
  input_->write_effects = write_effects;
  input_->mutation_result = std::move(mutation_result);
  if (transaction_access == ProgramTransactionAccess::Write) {
    input_->requires_database_snapshot = true;
  }
  return {};
}

ProgramResult<void> ProgramBuilder::MarkMayAbort() {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  input_->write_effects.may_abort = true;
  return {};
}

ProgramResult<void> ProgramBuilder::RequireDatabaseSnapshot() {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  input_->requires_database_snapshot = true;
  return {};
}

ProgramResult<void> ProgramBuilder::ReserveInstructionCapacity(std::size_t count) {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  if (count > limits_.maximum_instructions || count > std::numeric_limits<std::uint32_t>::max() ||
      count > input_->instructions.max_size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  input_->instructions.reserve(count);
  reserved_instruction_capacity_ = true;
  RefreshFastInsnRemaining();
  return {};
}

ProgramResult<void> ProgramBuilder::ReserveLabelCapacity(std::size_t count) {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  if (count > limits_.maximum_labels || count > std::numeric_limits<std::uint32_t>::max() ||
      count > std::vector<std::size_t>{}.max_size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::LabelLimitExceeded));
  }
  ReserveLabelAddresses(count);
  return {};
}

void ProgramBuilder::HintEmissionCapacity(EmissionCapacityHint hint) {
  if (owner_ == 0U || input_ == nullptr) [[unlikely]] {
    return;
  }
  if (hint.instructions <= input_->instructions.capacity() && !label_addresses_on_heap_ &&
      !label_patches_on_heap_ &&
      hint.labels <= std::min(kInlineLabelAddresses, kInlineLabelPatches) &&
      hint.constants <= input_->constants.capacity() &&
      hint.symbols <= input_->symbols.capacity() && hint.cursors <= input_->cursors.capacity() &&
      hint.write_cursors <= input_->write_cursors.capacity() &&
      hint.aggregates <= input_->aggregates.capacity()) [[likely]] {
    return;
  }
  if (hint.instructions > input_->instructions.capacity()) {
    const std::size_t max_by_bytes = limits_.maximum_owned_bytes / sizeof(Instruction);
    const std::size_t insn_cap =
        std::min({hint.instructions, limits_.maximum_instructions, max_by_bytes,
                  std::size_t{std::numeric_limits<std::uint32_t>::max()}});
    if (insn_cap > input_->instructions.capacity()) {
      input_->instructions.reserve(insn_cap);
    }
    RefreshFastInsnRemaining();
  }
  if (label_addresses_on_heap_ || hint.labels > kInlineLabelAddresses || label_patches_on_heap_ ||
      hint.labels > kInlineLabelPatches) {
    const std::size_t label_cap =
        std::min({hint.labels, limits_.maximum_labels,
                  std::size_t{std::numeric_limits<std::uint32_t>::max()}});
    ReserveLabelAddresses(label_cap);
    ReserveLabelPatches(label_cap);
  }
  const std::size_t reserve_budget = limits_.maximum_owned_bytes / 4U;
  const auto reserve_exact = [&]<typename T>(std::vector<T>& vec, std::size_t requested,
                                             std::size_t max_count) {
    if (requested == 0U || requested <= vec.capacity()) {
      return;
    }
    const std::size_t capped = std::min({requested, max_count, reserve_budget / sizeof(T),
                                         std::size_t{std::numeric_limits<std::uint32_t>::max()}});
    if (capped > vec.capacity()) {
      vec.reserve(capped);
    }
  };
  reserve_exact(input_->constants, hint.constants, limits_.maximum_constants);
  reserve_exact(input_->symbols, hint.symbols, limits_.maximum_symbols);
  reserve_exact(input_->cursors, hint.cursors, limits_.maximum_cursors);
  reserve_exact(input_->write_cursors, hint.write_cursors, limits_.maximum_cursors);
  reserve_exact(input_->aggregates, hint.aggregates, limits_.maximum_aggregates);
}

ProgramResult<Label> ProgramBuilder::CreateLabel() {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (label_address_count_ >= limits_.maximum_labels ||
      label_address_count_ >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::LabelLimitExceeded));
  }
  PushLabelAddress(kUnboundLabel);
  return Label(owner_, static_cast<std::uint32_t>(label_address_count_ - 1U));
}

ProgramResult<void> ProgramBuilder::CheckUsable() const noexcept {
  if (owner_ == 0 || input_ == nullptr) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidBuilder));
  }
  return {};
}

ProgramResult<void> ProgramBuilder::CheckLabel(Label label) const noexcept {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  if (label.owner_ != owner_) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ForeignLabel));
  }
  if (label.index_ >= label_address_count_) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidLabel));
  }
  return {};
}

ProgramResult<void> ProgramBuilder::BindLabel(Label label) {
  if (auto checked = CheckLabel(label); !checked) {
    return checked;
  }
  std::size_t& slot = label_addresses_on_heap_ ? cold_->label_addresses_[label.index_]
                                               : inline_label_addresses_[label.index_];
  if (slot != kUnboundLabel) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::LabelAlreadyBound));
  }
  slot = input_->instructions.size();
  return {};
}

void ProgramBuilder::NoteSummaryForInstruction(const Instruction& instruction) noexcept {
  switch (InstructionKindOf(instruction)) {
    case InstructionKind::Compare:
      NoteSummaryForOp(InstructionGet<CompareInstruction>(instruction));
      break;
    case InstructionKind::CallScalar:
      NoteSummaryForOp(InstructionGet<CallScalarInstruction>(instruction));
      break;
    case InstructionKind::CallColumnScalar:
      NoteSummaryForOp(InstructionGet<CallColumnScalarInstruction>(instruction));
      break;
    case InstructionKind::Rewind:
      NoteSummaryForOp(InstructionGet<RewindInstruction>(instruction));
      break;
    case InstructionKind::Last:
      NoteSummaryForOp(InstructionGet<LastInstruction>(instruction));
      break;
    case InstructionKind::Next:
      NoteSummaryForOp(InstructionGet<NextInstruction>(instruction));
      break;
    case InstructionKind::Previous:
      NoteSummaryForOp(InstructionGet<PreviousInstruction>(instruction));
      break;
    case InstructionKind::SeekRowId:
      NoteSummaryForOp(InstructionGet<SeekRowIdInstruction>(instruction));
      break;
    case InstructionKind::SeekTableRowId:
      NoteSummaryForOp(InstructionGet<SeekTableRowIdInstruction>(instruction));
      break;
    default:
      break;
  }
}

ProgramResult<InstructionAddress> ProgramBuilder::AppendInstruction(
    const Instruction& instruction) {
  if (fast_insn_remaining_ != 0U) [[likely]] {
    const auto address =
        InstructionAddress(static_cast<std::uint32_t>(input_->instructions.size()));
    --fast_insn_remaining_;
    owned_bytes_ += sizeof(Instruction);
    NoteSummaryForInstruction(instruction);
    input_->instructions.push_back(instruction);
    return address;
  }
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_->instructions.size() >= limits_.maximum_instructions ||
      input_->instructions.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(Instruction)); !reserved) {
    return std::unexpected(reserved.error());
  }
  const auto address = InstructionAddress(static_cast<std::uint32_t>(input_->instructions.size()));
  try {
    ReserveBuilderAppend(input_->instructions);
    input_->instructions.push_back(instruction);
  } catch (...) {
    owned_bytes_ -= sizeof(Instruction);
    RefreshFastInsnRemaining();
    throw;
  }
  NoteSummaryForInstruction(instruction);
  RefreshFastInsnRemaining();
  return address;
}

ProgramResult<InstructionAddress> ProgramBuilder::AppendPatched(const Instruction& instruction,
                                                                Label target) {
  if (fast_insn_remaining_ != 0U && target.owner_ == owner_ &&
      target.index_ < label_address_count_ && !label_patches_on_heap_ &&
      label_patch_count_ < kInlineLabelPatches) [[likely]] {
    const auto idx = static_cast<std::uint32_t>(input_->instructions.size());
    --fast_insn_remaining_;
    owned_bytes_ += sizeof(Instruction);
    NoteSummaryForInstruction(instruction);
    input_->instructions.push_back(instruction);
    inline_label_patches_[label_patch_count_++] = LabelPatch{
        .instruction_index = idx,
        .label_index = target.index_,
        .slot = 0U,
    };
    return InstructionAddress(idx);
  }
  if (auto checked = CheckLabel(target); !checked) {
    return std::unexpected(checked.error());
  }
  if (label_patch_count_ + 1U > kInlineLabelPatches) {
    const std::size_t cap =
        label_patches_on_heap_ ? cold_->label_patches_.capacity() : kInlineLabelPatches;
    if (cap < label_patch_count_ + 1U) {
      const std::size_t max_size = std::vector<LabelPatch>{}.max_size();
      const std::size_t doubled = cap > max_size / 2U ? max_size : cap * 2U;
      ReserveLabelPatches(std::max<std::size_t>(label_patch_count_ + 1U, doubled));
    }
  }
  auto addr = AppendInstruction(instruction);
  if (!addr) {
    return addr;
  }
  PushLabelPatch(LabelPatch{
      .instruction_index = addr->value(),
      .label_index = target.index_,
      .slot = 0U,
  });
  return addr;
}

ProgramResult<InstructionAddress> ProgramBuilder::AppendPatched2(const Instruction& instruction,
                                                                 Label target0, Label target1) {
  if (auto checked = CheckLabel(target0); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckLabel(target1); !checked) {
    return std::unexpected(checked.error());
  }
  if (label_patch_count_ + 2U > kInlineLabelPatches) {
    const std::size_t cap =
        label_patches_on_heap_ ? cold_->label_patches_.capacity() : kInlineLabelPatches;
    if (cap < label_patch_count_ + 2U) {
      const std::size_t max_size = std::vector<LabelPatch>{}.max_size();
      const std::size_t doubled = cap > max_size / 2U ? max_size : cap * 2U;
      ReserveLabelPatches(std::max<std::size_t>(label_patch_count_ + 2U, doubled));
    }
  }
  auto addr = AppendInstruction(instruction);
  if (!addr) {
    return addr;
  }
  PushLabelPatch(
      LabelPatch{.instruction_index = addr->value(), .label_index = target0.index_, .slot = 0U});
  PushLabelPatch(
      LabelPatch{.instruction_index = addr->value(), .label_index = target1.index_, .slot = 1U});
  return addr;
}

ProgramResult<InstructionAddress> ProgramBuilder::AppendPatched3(const Instruction& instruction,
                                                                 Label target0, Label target1,
                                                                 Label target2) {
  for (const Label target : {target0, target1, target2}) {
    if (auto checked = CheckLabel(target); !checked) {
      return std::unexpected(checked.error());
    }
  }
  if (label_patch_count_ + 3U > kInlineLabelPatches) {
    const std::size_t cap =
        label_patches_on_heap_ ? cold_->label_patches_.capacity() : kInlineLabelPatches;
    if (cap < label_patch_count_ + 3U) {
      const std::size_t max_size = std::vector<LabelPatch>{}.max_size();
      const std::size_t doubled = cap > max_size / 2U ? max_size : cap * 2U;
      ReserveLabelPatches(std::max<std::size_t>(label_patch_count_ + 3U, doubled));
    }
  }
  auto addr = AppendInstruction(instruction);
  if (!addr) {
    return addr;
  }
  PushLabelPatch(
      LabelPatch{.instruction_index = addr->value(), .label_index = target0.index_, .slot = 0U});
  PushLabelPatch(
      LabelPatch{.instruction_index = addr->value(), .label_index = target1.index_, .slot = 1U});
  PushLabelPatch(
      LabelPatch{.instruction_index = addr->value(), .label_index = target2.index_, .slot = 2U});
  return addr;
}

ProgramResult<InstructionAddress> ProgramBuilder::Append(Instruction instruction) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  switch (InstructionKindOf(instruction)) {
    case InstructionKind::Rewind:
    case InstructionKind::FilterVirtualCursor:
    case InstructionKind::Next:
    case InstructionKind::Last:
    case InstructionKind::Previous:
    case InstructionKind::RewindRowIdList:
    case InstructionKind::NextRowIdList:
    case InstructionKind::RewindSorter:
    case InstructionKind::NextSorter:
    case InstructionKind::CheckTopN:
    case InstructionKind::RewindTopN:
    case InstructionKind::NextTopN:
    case InstructionKind::RewindHashGroup:
    case InstructionKind::NextHashGroup:
    case InstructionKind::CheckHashJoin:
    case InstructionKind::ProbeHashJoin:
    case InstructionKind::NextHashJoin:
    case InstructionKind::InsertRelation:
    case InstructionKind::ContainsRelation:
    case InstructionKind::RewindRelation:
    case InstructionKind::NextRelation:
    case InstructionKind::PopRelation:
    case InstructionKind::CheckRelationLookup:
    case InstructionKind::CheckRelationMembership:
    case InstructionKind::ProbeRelationMembership:
    case InstructionKind::SeekRelationPrefix:
    case InstructionKind::NextRelationPrefix:
    case InstructionKind::SeekRowId:
    case InstructionKind::SeekIndex:
    case InstructionKind::CheckIndexRange:
    case InstructionKind::DeleteCurrentTable:
    case InstructionKind::CheckRowIdExists:
    case InstructionKind::FindUniqueIndexConflict:
    case InstructionKind::ResumeCoroutine:
    case InstructionKind::Jump:
    case InstructionKind::JumpIf:
    case InstructionKind::Once:
      return std::unexpected(MakeProgramError(ProgramErrorCode::BranchRequiresLabel));
    default:
      break;
  }
  return AppendInstruction(instruction);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitFilterVirtualCursor(
    CursorId cursor, std::int32_t idx_num, std::optional<SymbolId> idx_str,
    RegisterId first_argument, std::uint16_t argument_count, Label empty_target) {
  return AppendPatched(
      FilterVirtualCursorInstruction{
          .cursor = cursor,
          .idx_num = idx_num,
          .idx_str = idx_str.value_or(SymbolId{0}),
          .first_argument = first_argument,
          .empty_target = InstructionAddress{0},
          .argument_count = argument_count,
          .has_idx_str = idx_str.has_value(),
      },
      empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindRowIdList(RegisterId output,
                                                                      Label empty_target) {
  return AppendPatched(
      RewindRowIdListInstruction{.output = output, .empty_target = InstructionAddress{0}},
      empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextRowIdList(RegisterId output,
                                                                    Label next_target) {
  return AppendPatched(
      NextRowIdListInstruction{.output = output, .next_target = InstructionAddress{0}},
      next_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindSorter(SorterId sorter,
                                                                   Label empty_target) {
  return AppendPatched(
      RewindSorterInstruction{.sorter = sorter, .empty_target = InstructionAddress{0}},
      empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextSorter(SorterId sorter,
                                                                 Label next_target) {
  return AppendPatched(
      NextSorterInstruction{.sorter = sorter, .next_target = InstructionAddress{0}}, next_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckTopN(TopNId top_n, RegisterId first_key,
                                                                std::uint32_t key_count,
                                                                Label rejected_target) {
  return AppendPatched(
      CheckTopNInstruction{
          .top_n = top_n,
          .first_key = first_key,
          .key_count = key_count,
          .rejected_target = InstructionAddress{0},
      },
      rejected_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindTopN(TopNId top_n, Label empty_target) {
  return AppendPatched(RewindTopNInstruction{.top_n = top_n, .empty_target = InstructionAddress{0}},
                       empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextTopN(TopNId top_n, Label next_target) {
  return AppendPatched(NextTopNInstruction{.top_n = top_n, .next_target = InstructionAddress{0}},
                       next_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindHashGroup(HashGroupId hash_group,
                                                                      Label empty_target) {
  return AppendPatched(
      RewindHashGroupInstruction{.hash_group = hash_group, .empty_target = InstructionAddress{0}},
      empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextHashGroup(HashGroupId hash_group,
                                                                    Label next_target) {
  return AppendPatched(
      NextHashGroupInstruction{.hash_group = hash_group, .next_target = InstructionAddress{0}},
      next_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckHashJoin(HashJoinId hash_join,
                                                                    Label ready_target,
                                                                    Label empty_target) {
  return AppendPatched2(
      CheckHashJoinInstruction{
          .hash_join = hash_join,
          .ready_target = InstructionAddress{0},
          .empty_target = InstructionAddress{0},
      },
      ready_target, empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitProbeHashJoin(HashJoinId hash_join,
                                                                    RegisterId first_key,
                                                                    std::uint32_t key_count,
                                                                    Label missing_target) {
  return AppendPatched(
      ProbeHashJoinInstruction{
          .hash_join = hash_join,
          .first_key = first_key,
          .key_count = key_count,
          .missing_target = InstructionAddress{0},
      },
      missing_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextHashJoin(HashJoinId hash_join,
                                                                   Label next_target) {
  return AppendPatched(
      NextHashJoinInstruction{.hash_join = hash_join, .next_target = InstructionAddress{0}},
      next_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitInsertRelation(RelationId relation,
                                                                     RegisterId first_value,
                                                                     std::uint32_t value_count,
                                                                     RelationInsertMode mode,
                                                                     Label duplicate_target) {
  return AppendPatched(
      InsertRelationInstruction{
          .relation = relation,
          .first_value = first_value,
          .value_count = value_count,
          .mode = mode,
          .duplicate_target = InstructionAddress{0},
      },
      duplicate_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitContainsRelation(RelationId relation,
                                                                       RegisterId first_key,
                                                                       std::uint32_t key_count,
                                                                       Label found_target) {
  return AppendPatched(
      ContainsRelationInstruction{
          .relation = relation,
          .first_key = first_key,
          .key_count = key_count,
          .found_target = InstructionAddress{0},
      },
      found_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindRelation(RelationId relation,
                                                                     Label empty_target) {
  return AppendPatched(
      RewindRelationInstruction{.relation = relation, .empty_target = InstructionAddress{0}},
      empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextRelation(RelationId relation,
                                                                   Label next_target) {
  return AppendPatched(
      NextRelationInstruction{.relation = relation, .next_target = InstructionAddress{0}},
      next_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitPopRelation(RelationId relation,
                                                                  RegisterId first_output,
                                                                  std::uint32_t output_count,
                                                                  Label empty_target) {
  return AppendPatched(
      PopRelationInstruction{
          .relation = relation,
          .first_output = first_output,
          .output_count = output_count,
          .empty_target = InstructionAddress{0},
      },
      empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckRelationLookup(RelationId relation,
                                                                          Label ready_target,
                                                                          Label empty_target) {
  return AppendPatched2(
      CheckRelationLookupInstruction{
          .relation = relation,
          .ready_target = InstructionAddress{0},
          .empty_target = InstructionAddress{0},
      },
      ready_target, empty_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckRelationMembership(RelationId relation,
                                                                              Label ready_target) {
  return AppendPatched(
      CheckRelationMembershipInstruction{
          .relation = relation,
          .ready_target = InstructionAddress{0},
      },
      ready_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitProbeRelationMembership(RelationId relation,
                                                                              RegisterId key,
                                                                              Label found_target,
                                                                              Label missing_target,
                                                                              Label null_target) {
  return AppendPatched3(
      ProbeRelationMembershipInstruction{
          .relation = relation,
          .key = key,
          .found_target = InstructionAddress{0},
          .missing_target = InstructionAddress{0},
          .null_target = InstructionAddress{0},
      },
      found_target, missing_target, null_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitSeekRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label missing_target) {
  return AppendPatched(
      SeekRelationPrefixInstruction{
          .cursor = cursor,
          .first_key = first_key,
          .key_count = key_count,
          .missing_target = InstructionAddress{0},
      },
      missing_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label next_target) {
  return AppendPatched(
      NextRelationPrefixInstruction{
          .cursor = cursor,
          .first_key = first_key,
          .key_count = key_count,
          .next_target = InstructionAddress{0},
      },
      next_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitDeleteCurrentTable(CursorId cursor,
                                                                         Label exhausted_target) {
  return AppendPatched(
      DeleteCurrentTableInstruction{.cursor = cursor, .exhausted_target = InstructionAddress{0}},
      exhausted_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckRowIdExists(
    WriteCursorId cursor, RegisterId rowid, std::optional<RegisterId> ignored_rowid,
    Label not_found_target) {
  return AppendPatched(
      CheckRowIdExistsInstruction{
          .cursor = cursor,
          .rowid = rowid,
          .ignored_rowid = ignored_rowid,
          .not_found_target = InstructionAddress{0},
      },
      not_found_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitFindUniqueIndexConflict(
    WriteCursorId cursor, RegisterId first_key, std::optional<RegisterId> ignored_rowid,
    RegisterId conflict_rowid_output, Label no_conflict_target) {
  return AppendPatched(
      FindUniqueIndexConflictInstruction{
          .cursor = cursor,
          .first_key = first_key,
          .ignored_rowid = ignored_rowid,
          .conflict_rowid_output = conflict_rowid_output,
          .no_conflict_target = InstructionAddress{0},
      },
      no_conflict_target);
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitOnce(OnceId site, Label already_seen_target) {
  return AppendPatched(OnceInstruction{.site = site, .already_seen_target = InstructionAddress{0}},
                       already_seen_target);
}

std::span<const std::size_t> ProgramBuilder::BoundLabelAddresses() const noexcept {
  return label_addresses_on_heap_
             ? std::span<const std::size_t>{cold_->label_addresses_}
             : std::span<const std::size_t>{inline_label_addresses_.data(), label_address_count_};
}

ProgramResult<void> ProgramBuilder::PrepareForBuild(
    std::vector<ResultColumnMetadata> result_columns) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  const std::size_t instruction_count = input_->instructions.size();
  const std::size_t* const label_addrs_ptr =
      label_addresses_on_heap_ ? cold_->label_addresses_.data() : inline_label_addresses_.data();
  const std::size_t label_addrs_count =
      label_addresses_on_heap_ ? cold_->label_addresses_.size() : label_address_count_;
  for (std::size_t index = 0; index < label_addrs_count; ++index) {
    const std::size_t addr = label_addrs_ptr[index];
    if (addr == kUnboundLabel) [[unlikely]] {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::UnboundLabel, ProgramError::kNoInstruction, index));
    }
    if (addr >= instruction_count) [[unlikely]] {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::LabelTargetOutOfRange, ProgramError::kNoInstruction, index));
    }
  }
  if (result_columns.size() > limits_.maximum_result_columns ||
      result_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ResultColumnLimitExceeded));
  }
  std::size_t result_bytes = 0;
  for (const auto& column : result_columns) {
    const std::size_t bytes = ColumnOwnedBytes(column);
    if (bytes == std::numeric_limits<std::size_t>::max() || !CheckedAdd(bytes, &result_bytes)) {
      return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
    }
  }
  if (result_bytes > limits_.maximum_owned_bytes - owned_bytes_) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }

  const auto target_addr = [label_addrs_ptr](std::uint32_t label_index) noexcept {
    return InstructionAddress(static_cast<std::uint32_t>(label_addrs_ptr[label_index]));
  };
  if (cold_ != nullptr) [[unlikely]] {
    if (!cold_->subroutine_regions_.empty()) {
      input_->subroutines.reserve(cold_->subroutine_regions_.size());
      for (const ColdState::PendingSubroutine& region : cold_->subroutine_regions_) {
        input_->subroutines.push_back(SubroutineDescriptor{
            .entry = target_addr(region.entry.index_),
            .end = InstructionAddress{target_addr(region.last.index_).value() + 1U},
            .kind = region.kind,
        });
      }
    }
    if (!cold_->coroutine_regions_.empty()) {
      input_->coroutines.reserve(cold_->coroutine_regions_.size());
      for (const ColdState::PendingCoroutine& region : cold_->coroutine_regions_) {
        input_->coroutines.push_back(CoroutineDescriptor{
            .entry = target_addr(region.entry.index_),
            .end = InstructionAddress{target_addr(region.last.index_).value() + 1U},
            .first_output = region.first_output,
            .output_count = region.output_count,
            .kind = region.kind,
        });
      }
    }
  }

  // Patch only branch instructions in-place (zero instruction copies!).
  const LabelPatch* const patches_ptr =
      label_patches_on_heap_ ? cold_->label_patches_.data() : inline_label_patches_.data();
  const std::size_t patches_count =
      label_patches_on_heap_ ? cold_->label_patches_.size() : label_patch_count_;
  Instruction* const insns_ptr = input_->instructions.data();
  for (std::size_t pi = 0U; pi < patches_count; ++pi) {
    const LabelPatch& patch = patches_ptr[pi];
    Instruction& inst = insns_ptr[patch.instruction_index];
    const InstructionAddress addr = target_addr(patch.label_index);
    switch (InstructionKindOf(inst)) {
      case InstructionKind::Jump:
        InstructionGet<JumpInstruction>(inst).target = addr;
        break;
      case InstructionKind::JumpIf:
        InstructionGet<JumpIfInstruction>(inst).target = addr;
        break;
      case InstructionKind::Once:
        InstructionGet<OnceInstruction>(inst).already_seen_target = addr;
        break;
      case InstructionKind::Rewind:
        InstructionGet<RewindInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::FilterVirtualCursor:
        InstructionGet<FilterVirtualCursorInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::Next:
        InstructionGet<NextInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::Last:
        InstructionGet<LastInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::Previous:
        InstructionGet<PreviousInstruction>(inst).previous_target = addr;
        break;
      case InstructionKind::RewindRowIdList:
        InstructionGet<RewindRowIdListInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::NextRowIdList:
        InstructionGet<NextRowIdListInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::RewindSorter:
        InstructionGet<RewindSorterInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::NextSorter:
        InstructionGet<NextSorterInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::CheckTopN:
        InstructionGet<CheckTopNInstruction>(inst).rejected_target = addr;
        break;
      case InstructionKind::RewindTopN:
        InstructionGet<RewindTopNInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::NextTopN:
        InstructionGet<NextTopNInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::RewindHashGroup:
        InstructionGet<RewindHashGroupInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::NextHashGroup:
        InstructionGet<NextHashGroupInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::CheckHashJoin: {
        auto& op = InstructionGet<CheckHashJoinInstruction>(inst);
        if (patch.slot == 0U) {
          op.ready_target = addr;
        } else {
          op.empty_target = addr;
        }
        break;
      }
      case InstructionKind::ProbeHashJoin:
        InstructionGet<ProbeHashJoinInstruction>(inst).missing_target = addr;
        break;
      case InstructionKind::NextHashJoin:
        InstructionGet<NextHashJoinInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::InsertRelation:
        InstructionGet<InsertRelationInstruction>(inst).duplicate_target = addr;
        break;
      case InstructionKind::ContainsRelation:
        InstructionGet<ContainsRelationInstruction>(inst).found_target = addr;
        break;
      case InstructionKind::RewindRelation:
        InstructionGet<RewindRelationInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::NextRelation:
        InstructionGet<NextRelationInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::PopRelation:
        InstructionGet<PopRelationInstruction>(inst).empty_target = addr;
        break;
      case InstructionKind::CheckRelationLookup: {
        auto& op = InstructionGet<CheckRelationLookupInstruction>(inst);
        if (patch.slot == 0U) {
          op.ready_target = addr;
        } else {
          op.empty_target = addr;
        }
        break;
      }
      case InstructionKind::CheckRelationMembership:
        InstructionGet<CheckRelationMembershipInstruction>(inst).ready_target = addr;
        break;
      case InstructionKind::ProbeRelationMembership: {
        auto& op = InstructionGet<ProbeRelationMembershipInstruction>(inst);
        if (patch.slot == 0U) {
          op.found_target = addr;
        } else if (patch.slot == 1U) {
          op.missing_target = addr;
        } else {
          op.null_target = addr;
        }
        break;
      }
      case InstructionKind::SeekRelationPrefix:
        InstructionGet<SeekRelationPrefixInstruction>(inst).missing_target = addr;
        break;
      case InstructionKind::NextRelationPrefix:
        InstructionGet<NextRelationPrefixInstruction>(inst).next_target = addr;
        break;
      case InstructionKind::SeekRowId:
        InstructionGet<SeekRowIdInstruction>(inst).missing_target = addr;
        break;
      case InstructionKind::SeekIndex:
        InstructionGet<SeekIndexInstruction>(inst).missing_target = addr;
        break;
      case InstructionKind::CheckIndexRange:
        InstructionGet<CheckIndexRangeInstruction>(inst).end_target = addr;
        break;
      case InstructionKind::DeleteCurrentTable:
        InstructionGet<DeleteCurrentTableInstruction>(inst).exhausted_target = addr;
        break;
      case InstructionKind::CheckRowIdExists:
        InstructionGet<CheckRowIdExistsInstruction>(inst).not_found_target = addr;
        break;
      case InstructionKind::FindUniqueIndexConflict:
        InstructionGet<FindUniqueIndexConflictInstruction>(inst).no_conflict_target = addr;
        break;
      case InstructionKind::ResumeCoroutine:
        InstructionGet<ResumeCoroutineInstruction>(inst).exhausted_target = addr;
        break;
      default:
        std::terminate();
    }
  }

  input_->result_columns = std::move(result_columns);
  return {};
}

ProgramResult<BytecodeProgram> ProgramBuilder::Build(
    std::vector<ResultColumnMetadata> result_columns) && {
  if (auto ready = PrepareForBuild(std::move(result_columns)); !ready) {
    owner_ = 0U;
    fast_insn_remaining_ = 0U;
    input_ = nullptr;
    borrowed_slot_.reset();
    owned_input_.reset();
    return std::unexpected(ready.error());
  }
  auto out = BytecodeProgram::CreateFromBuilder(std::move(*input_), limits_,
                                                reserved_instruction_capacity_);
  owner_ = 0U;
  fast_insn_remaining_ = 0U;
  input_ = nullptr;
  borrowed_slot_.reset();
  owned_input_.reset();
  return out;
}

ProgramResult<std::shared_ptr<BytecodeProgram>> ProgramBuilder::BuildShared(
    std::vector<ResultColumnMetadata> result_columns) && {
  if (auto ready = PrepareForBuild(std::move(result_columns)); !ready) {
    owner_ = 0U;
    fast_insn_remaining_ = 0U;
    input_ = nullptr;
    borrowed_slot_.reset();
    owned_input_.reset();
    return std::unexpected(ready.error());
  }
  if (borrowed_slot_ != nullptr && input_ == &borrowed_slot_->input_) {
    bytecode_detail::ProgramAnalysis verified{};
    if (auto status = bytecode_detail::VerifyBuilderInput(*input_, limits_, verified,
                                                          BoundLabelAddresses(), true);
        !status) {
      owner_ = 0U;
      fast_insn_remaining_ = 0U;
      input_ = nullptr;
      borrowed_slot_.reset();
      owned_input_.reset();
      return std::unexpected(status.error());
    }
    std::shared_ptr<BytecodeProgram> out = std::move(borrowed_slot_);
    owner_ = 0U;
    fast_insn_remaining_ = 0U;
    input_ = nullptr;
    owned_input_.reset();
    out->metrics_ = verified.metrics;
    out->execution_summary_ = verified.execution_summary;
    if (!verified.relation_borrowers.empty() || !out->relation_borrowers_.empty()) {
      out->relation_borrowers_ = std::move(verified.relation_borrowers);
    }
    if (!verified.coroutine_ownership.empty() || !out->coroutine_ownership_.empty()) {
      out->coroutine_ownership_ = std::move(verified.coroutine_ownership);
    }
    return out;
  }
  auto out = BytecodeProgram::CreateSharedFromBuilder(std::move(*input_), limits_,
                                                      reserved_instruction_capacity_);
  owner_ = 0U;
  fast_insn_remaining_ = 0U;
  input_ = nullptr;
  borrowed_slot_.reset();
  owned_input_.reset();
  return out;
}

}  // namespace modern_sqlite
