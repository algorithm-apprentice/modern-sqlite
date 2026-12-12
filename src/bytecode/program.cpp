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
using bytecode_detail::CheckTextAndMetadata;
using bytecode_detail::CloneProgramInput;
using bytecode_detail::ComputeOwnedBytes;
using bytecode_detail::CoroutineContains;
using bytecode_detail::DynamicValueBytes;
using bytecode_detail::ErrorAt;
using bytecode_detail::IsCoroutineRegion;
using bytecode_detail::IsEphemeralCursor;
using bytecode_detail::IsValid;
using bytecode_detail::IsValidText;
using bytecode_detail::kUnboundLabel;
using bytecode_detail::MakeProgramError;
using bytecode_detail::NormalizeRequiresDatabaseSnapshot;
using bytecode_detail::OwnedByteMeasure;
using bytecode_detail::ProgramAnalysis;
using bytecode_detail::ReserveBuilderAppend;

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

InstructionKind InstructionKindOf(const Instruction& instruction) noexcept {
  return static_cast<InstructionKind>(instruction.index());
}

std::string_view InstructionKindName(InstructionKind kind) noexcept {
  switch (kind) {
    case InstructionKind::Halt:
      return "halt";
    case InstructionKind::LoadConstant:
      return "load_constant";
    case InstructionKind::LoadParameter:
      return "load_parameter";
    case InstructionKind::Copy:
      return "copy";
    case InstructionKind::Unary:
      return "unary";
    case InstructionKind::Binary:
      return "binary";
    case InstructionKind::ApplyAffinity:
      return "apply_affinity";
    case InstructionKind::MustBeInteger:
      return "must_be_integer";
    case InstructionKind::RealAffinity:
      return "real_affinity";
    case InstructionKind::RealStorageAffinity:
      return "real_storage_affinity";
    case InstructionKind::Cast:
      return "cast";
    case InstructionKind::OpenRead:
      return "open_read";
    case InstructionKind::OpenMutation:
      return "open_mutation";
    case InstructionKind::OpenWrite:
      return "open_write";
    case InstructionKind::Close:
      return "close";
    case InstructionKind::CloseWrite:
      return "close_write";
    case InstructionKind::Rewind:
      return "rewind";
    case InstructionKind::Next:
      return "next";
    case InstructionKind::Last:
      return "last";
    case InstructionKind::Previous:
      return "previous";
    case InstructionKind::NullRow:
      return "null_row";
    case InstructionKind::CallSubroutine:
      return "call_subroutine";
    case InstructionKind::ReturnSubroutine:
      return "return_subroutine";
    case InstructionKind::ClearRowIdList:
      return "clear_rowid_list";
    case InstructionKind::AppendRowIdList:
      return "append_rowid_list";
    case InstructionKind::RewindRowIdList:
      return "rewind_rowid_list";
    case InstructionKind::NextRowIdList:
      return "next_rowid_list";
    case InstructionKind::SeekRowId:
      return "seek_rowid";
    case InstructionKind::SeekTableRowId:
      return "seek_table_rowid";
    case InstructionKind::SeekIndex:
      return "seek_index";
    case InstructionKind::CheckIndexRange:
      return "check_index_range";
    case InstructionKind::ReadField:
      return "read_field";
    case InstructionKind::ReadRowId:
      return "read_rowid";
    case InstructionKind::ResolveInsertRowId:
      return "resolve_insert_rowid";
    case InstructionKind::CheckInsertRowId:
      return "check_insert_rowid";
    case InstructionKind::CheckUpdateRowId:
      return "check_update_rowid";
    case InstructionKind::BuildTableRecord:
      return "build_table_record";
    case InstructionKind::CheckUniqueIndex:
      return "check_unique_index";
    case InstructionKind::InsertIndex:
      return "insert_index";
    case InstructionKind::InsertSorterIndex:
      return "insert_sorter_index";
    case InstructionKind::DeleteIndex:
      return "delete_index";
    case InstructionKind::InsertTable:
      return "insert_table";
    case InstructionKind::DeleteTable:
      return "delete_table";
    case InstructionKind::DeleteCurrentTable:
      return "delete_current_table";
    case InstructionKind::UpdateCurrentTable:
      return "update_current_table";
    case InstructionKind::UpdateTable:
      return "update_table";
    case InstructionKind::EnsureDatabaseInitialized:
      return "ensure_database_initialized";
    case InstructionKind::CreateTableRoot:
      return "create_table_root";
    case InstructionKind::CreateIndexRoot:
      return "create_index_root";
    case InstructionKind::ClearStat1:
      return "clear_stat1";
    case InstructionKind::ComputeIndexStat1:
      return "compute_index_stat1";
    case InstructionKind::ComputeTableStat1:
      return "compute_table_stat1";
    case InstructionKind::IncrementSchemaCookie:
      return "increment_schema_cookie";
    case InstructionKind::Compare:
      return "compare";
    case InstructionKind::CallScalar:
      return "call_scalar";
    case InstructionKind::CallColumnScalar:
      return "call_column_scalar";
    case InstructionKind::InitCoroutine:
      return "init_coroutine";
    case InstructionKind::ResumeCoroutine:
      return "resume_coroutine";
    case InstructionKind::YieldCoroutine:
      return "yield_coroutine";
    case InstructionKind::EndCoroutine:
      return "end_coroutine";
    case InstructionKind::CancelCoroutine:
      return "cancel_coroutine";
    case InstructionKind::EncodeRecord:
      return "encode_record";
    case InstructionKind::Move:
      return "move";
    case InstructionKind::InsertEncodedSorter:
      return "insert_encoded_sorter";
    case InstructionKind::InsertEncodedTopN:
      return "insert_encoded_top_n";
    case InstructionKind::Jump:
      return "jump";
    case InstructionKind::JumpIf:
      return "jump_if";
    case InstructionKind::ResultRow:
      return "result_row";
    case InstructionKind::OpenSorter:
      return "open_sorter";
    case InstructionKind::InsertSorter:
      return "insert_sorter";
    case InstructionKind::RewindSorter:
      return "rewind_sorter";
    case InstructionKind::ReadSorterField:
      return "read_sorter_field";
    case InstructionKind::NextSorter:
      return "next_sorter";
    case InstructionKind::ResetSorter:
      return "reset_sorter";
    case InstructionKind::CloseSorter:
      return "close_sorter";
    case InstructionKind::OpenTopN:
      return "open_top_n";
    case InstructionKind::CheckTopN:
      return "check_top_n";
    case InstructionKind::InsertTopN:
      return "insert_top_n";
    case InstructionKind::RewindTopN:
      return "rewind_top_n";
    case InstructionKind::ReadTopNField:
      return "read_top_n_field";
    case InstructionKind::NextTopN:
      return "next_top_n";
    case InstructionKind::ResetTopN:
      return "reset_top_n";
    case InstructionKind::CloseTopN:
      return "close_top_n";
    case InstructionKind::OpenRelation:
      return "open_relation";
    case InstructionKind::InsertRelation:
      return "insert_relation";
    case InstructionKind::ContainsRelation:
      return "contains_relation";
    case InstructionKind::DeleteRelation:
      return "delete_relation";
    case InstructionKind::RewindRelation:
      return "rewind_relation";
    case InstructionKind::ReadRelationField:
      return "read_relation_field";
    case InstructionKind::NextRelation:
      return "next_relation";
    case InstructionKind::PopRelation:
      return "pop_relation";
    case InstructionKind::ResetRelation:
      return "reset_relation";
    case InstructionKind::CloseRelation:
      return "close_relation";
    case InstructionKind::CompareRecords:
      return "compare_records";
    case InstructionKind::OpenAggregate:
      return "open_aggregate";
    case InstructionKind::StepAggregate:
      return "step_aggregate";
    case InstructionKind::FinalizeAggregate:
      return "finalize_aggregate";
    case InstructionKind::ResetAggregate:
      return "reset_aggregate";
    case InstructionKind::CloseAggregate:
      return "close_aggregate";
    case InstructionKind::EvaluateWindow:
      return "evaluate_window";
    case InstructionKind::CurrentTime:
      return "current_time";
    case InstructionKind::HaltConstraint:
      return "halt_constraint";
    case InstructionKind::CheckRowIdExists:
      return "check_rowid_exists";
    case InstructionKind::FindUniqueIndexConflict:
      return "find_unique_index_conflict";
    case InstructionKind::DeleteConflictingRow:
      return "delete_conflicting_row";
    case InstructionKind::LoadAutoIncrement:
      return "load_autoincrement";
    case InstructionKind::UpdateAutoIncrementMax:
      return "update_autoincrement_max";
    case InstructionKind::StoreAutoIncrement:
      return "store_autoincrement";
    case InstructionKind::Raise:
      return "raise";
    case InstructionKind::StrictTypeCheck:
      return "strict_type_check";
    case InstructionKind::FilterVirtualCursor:
      return "filter_virtual_cursor";
    case InstructionKind::OpenHashGroup:
      return "open_hash_group";
    case InstructionKind::StepHashGroup:
      return "step_hash_group";
    case InstructionKind::RewindHashGroup:
      return "rewind_hash_group";
    case InstructionKind::ReadHashGroupField:
      return "read_hash_group_field";
    case InstructionKind::NextHashGroup:
      return "next_hash_group";
    case InstructionKind::CloseHashGroup:
      return "close_hash_group";
    case InstructionKind::OpenHashJoin:
      return "open_hash_join";
    case InstructionKind::CheckHashJoin:
      return "check_hash_join";
    case InstructionKind::BuildHashJoin:
      return "build_hash_join";
    case InstructionKind::SealHashJoin:
      return "seal_hash_join";
    case InstructionKind::ProbeHashJoin:
      return "probe_hash_join";
    case InstructionKind::NextHashJoin:
      return "next_hash_join";
    case InstructionKind::ReadHashJoinField:
      return "read_hash_join_field";
    case InstructionKind::NullHashJoin:
      return "null_hash_join";
    case InstructionKind::CloseHashJoin:
      return "close_hash_join";
    case InstructionKind::CheckRelationLookup:
      return "check_relation_lookup";
    case InstructionKind::CheckRelationMembership:
      return "check_relation_membership";
    case InstructionKind::ProbeRelationMembership:
      return "probe_relation_membership";
    case InstructionKind::Once:
      return "once";
    case InstructionKind::SealRelation:
      return "seal_relation";
    case InstructionKind::SeekRelationPrefix:
      return "seek_relation_prefix";
    case InstructionKind::NextRelationPrefix:
      return "next_relation_prefix";
  }
  return "unknown";
}

ErrorCode ProgramError::base_error_code() const noexcept {
  switch (code) {
    case ProgramErrorCode::InstructionLimitExceeded:
    case ProgramErrorCode::RegisterLimitExceeded:
    case ProgramErrorCode::CursorLimitExceeded:
    case ProgramErrorCode::SorterLimitExceeded:
    case ProgramErrorCode::TopNLimitExceeded:
    case ProgramErrorCode::RelationLimitExceeded:
    case ProgramErrorCode::RecordComparisonLimitExceeded:
    case ProgramErrorCode::ParameterLimitExceeded:
    case ProgramErrorCode::ConstantLimitExceeded:
    case ProgramErrorCode::SymbolLimitExceeded:
    case ProgramErrorCode::ResultColumnLimitExceeded:
    case ProgramErrorCode::LabelLimitExceeded:
    case ProgramErrorCode::OwnedBytesLimitExceeded:
    case ProgramErrorCode::AnalysisLimitExceeded:
    case ProgramErrorCode::AnalysisWorkLimitExceeded:
    case ProgramErrorCode::AggregateLimitExceeded:
    case ProgramErrorCode::HashGroupLimitExceeded:
    case ProgramErrorCode::HashJoinLimitExceeded:
      return ErrorCode::TooLarge;
    case ProgramErrorCode::EmptyProgram:
    case ProgramErrorCode::InvalidRootPage:
    case ProgramErrorCode::InvalidCursorDescriptor:
    case ProgramErrorCode::InvalidExecutionMetadata:
    case ProgramErrorCode::InvalidRegister:
    case ProgramErrorCode::InvalidRegisterRange:
    case ProgramErrorCode::InvalidParameter:
    case ProgramErrorCode::InvalidConstant:
    case ProgramErrorCode::InvalidSymbol:
    case ProgramErrorCode::InvalidCursor:
    case ProgramErrorCode::InvalidSorter:
    case ProgramErrorCode::InvalidTopN:
    case ProgramErrorCode::InvalidRelation:
    case ProgramErrorCode::InvalidRecordComparison:
    case ProgramErrorCode::InvalidOrderingDescriptor:
    case ProgramErrorCode::InvalidField:
    case ProgramErrorCode::InvalidBranchTarget:
    case ProgramErrorCode::InvalidEnumValue:
    case ProgramErrorCode::InvalidText:
    case ProgramErrorCode::ResultShapeMismatch:
    case ProgramErrorCode::BranchRequiresLabel:
    case ProgramErrorCode::InvalidBuilder:
    case ProgramErrorCode::ForeignLabel:
    case ProgramErrorCode::InvalidLabel:
    case ProgramErrorCode::LabelAlreadyBound:
    case ProgramErrorCode::UnboundLabel:
    case ProgramErrorCode::LabelTargetOutOfRange:
    case ProgramErrorCode::UninitializedRegister:
    case ProgramErrorCode::CursorAlreadyOpen:
    case ProgramErrorCode::CursorAlreadyClosed:
    case ProgramErrorCode::CursorNotOpen:
    case ProgramErrorCode::CursorNotPositioned:
    case ProgramErrorCode::CursorStateConflict:
    case ProgramErrorCode::CapabilityAlreadyOpen:
    case ProgramErrorCode::CapabilityAlreadyClosed:
    case ProgramErrorCode::CapabilityNotOpen:
    case ProgramErrorCode::CapabilityNotWriting:
    case ProgramErrorCode::CapabilityNotPositioned:
    case ProgramErrorCode::CapabilityStateConflict:
    case ProgramErrorCode::TopNCandidatePending:
    case ProgramErrorCode::TopNCandidateRequired:
    case ProgramErrorCode::RowIdOperationRequiresRowIdTable:
    case ProgramErrorCode::IndexOperationRequiresIndex:
    case ProgramErrorCode::FallthroughPastEnd:
    case ProgramErrorCode::UnreachableInstruction:
    case ProgramErrorCode::InvalidAggregate:
    case ProgramErrorCode::InvalidAggregateDescriptor:
    case ProgramErrorCode::InvalidSubroutine:
    case ProgramErrorCode::InvalidSubroutineDescriptor:
    case ProgramErrorCode::RecursiveSubroutine:
    case ProgramErrorCode::InvalidSubroutineControl:
    case ProgramErrorCode::InvalidCoroutine:
    case ProgramErrorCode::InvalidCoroutineDescriptor:
    case ProgramErrorCode::InvalidCoroutineControl:
    case ProgramErrorCode::UninitializedCoroutine:
    case ProgramErrorCode::CoroutineStateConflict:
    case ProgramErrorCode::CoroutineRegisterConflict:
    case ProgramErrorCode::InvalidOnceSite:
    case ProgramErrorCode::InvalidHashGroup:
    case ProgramErrorCode::InvalidHashGroupDescriptor:
    case ProgramErrorCode::InvalidHashJoin:
    case ProgramErrorCode::InvalidHashJoinDescriptor:
      return ErrorCode::Misuse;
  }
  return ErrorCode::Internal;
}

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
  if (auto checked = CheckInstructions(input); !checked) {
    return std::unexpected(checked.error());
  }
  return AnalyzeProgram(input, limits, *owned_bytes);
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
  if (auto checked = CheckDescriptors(input); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckInstructions(input); !checked) {
    return std::unexpected(checked.error());
  }

  ProgramInput canonical = CloneProgramInput(input);
  auto verified = VerifyProgramAnalysis(canonical, limits);
  if (!verified) {
    return std::unexpected(verified.error());
  }
  return BytecodeProgram(std::move(canonical), verified->metrics,
                         std::move(verified->relation_borrowers),
                         std::move(verified->coroutine_ownership));
}

ProgramResult<BytecodeProgram> BytecodeProgram::Create(ProgramInput&& input, ProgramLimits limits) {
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
  if (auto checked = CheckDescriptors(input); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckInstructions(input); !checked) {
    return std::unexpected(checked.error());
  }

  ProgramInput canonical = std::move(input);
  NormalizeRequiresDatabaseSnapshot(canonical);
  auto verified = VerifyProgramAnalysis(canonical, limits);
  if (!verified) {
    return std::unexpected(verified.error());
  }
  return BytecodeProgram(std::move(canonical), verified->metrics,
                         std::move(verified->relation_borrowers),
                         std::move(verified->coroutine_ownership));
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

const Instruction& BytecodeProgram::instruction(InstructionAddress address) const noexcept {
  return input_.instructions[address.value()];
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

ProgramBuilder::ProgramBuilder(std::uint64_t owner, SchemaVersionRequirement schema_version,
                               ProgramResourceCounts resources, ProgramLimits limits) noexcept
    : owner_(owner), limits_(limits) {
  input_.schema_version = schema_version;
  input_.register_count = resources.registers;
  input_.parameter_count = resources.parameters;
}

ProgramBuilder::ProgramBuilder(ProgramBuilder&& other) noexcept
    : owner_(std::exchange(other.owner_, 0)),
      limits_(other.limits_),
      owned_bytes_(std::exchange(other.owned_bytes_, 0)),
      input_(std::move(other.input_)),
      pending_(std::move(other.pending_)),
      label_addresses_(std::move(other.label_addresses_)),
      subroutine_regions_(std::move(other.subroutine_regions_)),
      coroutine_regions_(std::move(other.coroutine_regions_)) {}

ProgramBuilder& ProgramBuilder::operator=(ProgramBuilder&& other) noexcept {
  if (this != &other) {
    owner_ = std::exchange(other.owner_, 0);
    limits_ = other.limits_;
    owned_bytes_ = std::exchange(other.owned_bytes_, 0);
    input_ = std::move(other.input_);
    pending_ = std::move(other.pending_);
    label_addresses_ = std::move(other.label_addresses_);
    subroutine_regions_ = std::move(other.subroutine_regions_);
    coroutine_regions_ = std::move(other.coroutine_regions_);
  }
  return *this;
}

ProgramResult<ProgramBuilder> ProgramBuilder::Create(SchemaVersionRequirement schema_version,
                                                     ProgramResourceCounts resources,
                                                     ProgramLimits limits) {
  if (static_cast<std::size_t>(resources.registers) > limits.maximum_registers) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RegisterLimitExceeded));
  }
  if (static_cast<std::size_t>(resources.parameters) > limits.maximum_parameters) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::ParameterLimitExceeded));
  }
  static std::atomic<std::uint64_t> next_owner{1};
  const std::uint64_t owner = next_owner.fetch_add(1, std::memory_order_relaxed);
  if (owner == 0) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidLabel));
  }
  return ProgramBuilder(owner, schema_version, resources, limits);
}

ProgramResult<RegisterId> ProgramBuilder::AllocateRegisters(std::size_t count) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  const std::size_t limit =
      std::min(limits_.maximum_registers,
               static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()));
  if (count > limit - input_.register_count) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::RegisterLimitExceeded));
  }
  const RegisterId first{input_.register_count};
  input_.register_count += static_cast<std::uint32_t>(count);
  return first;
}

ProgramResult<OnceId> ProgramBuilder::AddOnceSite() {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.once_site_count >= limits_.maximum_instructions ||
      input_.once_site_count == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  return OnceId{input_.once_site_count++};
}

ProgramResult<void> ProgramBuilder::ReserveOwnedBytes(std::size_t bytes) noexcept {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  if (bytes > limits_.maximum_owned_bytes - owned_bytes_) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::OwnedBytesLimitExceeded));
  }
  owned_bytes_ += bytes;
  return {};
}

ProgramResult<ConstantId> ProgramBuilder::AddConstant(SqlValue value) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.constants.size() >= limits_.maximum_constants ||
      input_.constants.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.constants);
    input_.constants.push_back(std::move(value));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return ConstantId(static_cast<std::uint32_t>(input_.constants.size() - 1));
}

ProgramResult<SymbolId> ProgramBuilder::AddSymbol(std::string symbol) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.symbols.size() >= limits_.maximum_symbols ||
      input_.symbols.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.symbols);
    input_.symbols.push_back(std::move(symbol));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return SymbolId(static_cast<std::uint32_t>(input_.symbols.size() - 1));
}

ProgramResult<CursorId> ProgramBuilder::AddCursor(ReadCursorDescriptor cursor) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.cursors.size() >= limits_.maximum_cursors ||
      input_.cursors.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.cursors);
    input_.cursors.push_back(std::move(cursor));
    input_.requires_database_snapshot |=
        (!IsEphemeralCursor(input_.cursors.back().storage) &&
         input_.cursors.back().storage != CursorStorageKind::VirtualTable);
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return CursorId(static_cast<std::uint32_t>(input_.cursors.size() - 1));
}

ProgramResult<WriteCursorId> ProgramBuilder::AddWriteCursor(WriteCursorDescriptor cursor) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.cursors.size() >= limits_.maximum_cursors ||
      input_.write_cursors.size() >= limits_.maximum_cursors - input_.cursors.size() ||
      input_.write_cursors.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.write_cursors);
    input_.write_cursors.push_back(std::move(cursor));
    input_.requires_database_snapshot = true;
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return WriteCursorId(static_cast<std::uint32_t>(input_.write_cursors.size() - 1));
}

ProgramResult<SorterId> ProgramBuilder::AddSorter(OrderingRecordDescriptor sorter) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.sorters.size() >= limits_.maximum_sorters ||
      input_.sorters.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.sorters);
    input_.sorters.push_back(std::move(sorter));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return SorterId(static_cast<std::uint32_t>(input_.sorters.size() - 1U));
}

ProgramResult<TopNId> ProgramBuilder::AddTopN(OrderingRecordDescriptor top_n) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.top_ns.size() >= limits_.maximum_top_ns ||
      input_.top_ns.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.top_ns);
    input_.top_ns.push_back(std::move(top_n));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return TopNId(static_cast<std::uint32_t>(input_.top_ns.size() - 1U));
}

ProgramResult<HashGroupId> ProgramBuilder::AddHashGroup(HashGroupDescriptor hash_group) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.hash_groups.size() >= limits_.maximum_hash_groups ||
      input_.hash_groups.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.hash_groups);
    input_.hash_groups.push_back(std::move(hash_group));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return HashGroupId(static_cast<std::uint32_t>(input_.hash_groups.size() - 1U));
}

ProgramResult<HashJoinId> ProgramBuilder::AddHashJoin(HashJoinDescriptor hash_join) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.hash_joins.size() >= limits_.maximum_hash_joins ||
      input_.hash_joins.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.hash_joins);
    input_.hash_joins.push_back(std::move(hash_join));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return HashJoinId(static_cast<std::uint32_t>(input_.hash_joins.size() - 1U));
}

ProgramResult<RelationId> ProgramBuilder::AddRelation(OrderingRecordDescriptor relation) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.relations.size() >= limits_.maximum_relations ||
      input_.relations.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.relations);
    input_.relations.push_back(std::move(relation));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return RelationId(static_cast<std::uint32_t>(input_.relations.size() - 1U));
}

ProgramResult<RecordComparisonId> ProgramBuilder::AddRecordComparison(
    RecordComparisonDescriptor comparison) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.record_comparisons.size() >= limits_.maximum_record_comparisons ||
      input_.record_comparisons.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.record_comparisons);
    input_.record_comparisons.push_back(std::move(comparison));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return RecordComparisonId(static_cast<std::uint32_t>(input_.record_comparisons.size() - 1U));
}

ProgramResult<AggregateId> ProgramBuilder::AddAggregate(AggregateDescriptor aggregate) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.aggregates.size() >= limits_.maximum_aggregates ||
      input_.aggregates.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::AggregateLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(AggregateDescriptor)); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(input_.aggregates);
    input_.aggregates.push_back(aggregate);
  } catch (...) {
    owned_bytes_ -= sizeof(AggregateDescriptor);
    throw;
  }
  return AggregateId(static_cast<std::uint32_t>(input_.aggregates.size() - 1U));
}

ProgramResult<WindowId> ProgramBuilder::AddWindow(WindowDescriptor window) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.windows.size() >= limits_.maximum_aggregates ||
      input_.windows.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.windows);
    input_.windows.push_back(std::move(window));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return WindowId(static_cast<std::uint32_t>(input_.windows.size() - 1U));
}

ProgramResult<ConflictDeleteId> ProgramBuilder::AddConflictDelete(
    ConflictDeleteDescriptor descriptor) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (input_.conflict_deletes.size() >= limits_.maximum_cursors ||
      input_.conflict_deletes.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
    ReserveBuilderAppend(input_.conflict_deletes);
    input_.conflict_deletes.push_back(std::move(descriptor));
  } catch (...) {
    owned_bytes_ -= bytes;
    throw;
  }
  return ConflictDeleteId(static_cast<std::uint32_t>(input_.conflict_deletes.size() - 1U));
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
  if (subroutine_regions_.size() >= limits_.maximum_instructions ||
      subroutine_regions_.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(SubroutineDescriptor)); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(subroutine_regions_);
    subroutine_regions_.push_back(PendingSubroutine{.entry = entry, .last = last, .kind = kind});
  } catch (...) {
    owned_bytes_ -= sizeof(SubroutineDescriptor);
    throw;
  }
  return SubroutineId(static_cast<std::uint32_t>(subroutine_regions_.size() - 1U));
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
  if (coroutine_regions_.size() >= limits_.maximum_instructions ||
      coroutine_regions_.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  if (first_output.value() > input_.register_count ||
      output_count > input_.register_count - first_output.value()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidCoroutineDescriptor));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(CoroutineDescriptor)); !reserved) {
    return std::unexpected(reserved.error());
  }
  try {
    ReserveBuilderAppend(coroutine_regions_);
    coroutine_regions_.push_back(PendingCoroutine{.entry = entry,
                                                  .last = last,
                                                  .first_output = first_output,
                                                  .output_count = output_count,
                                                  .kind = kind});
  } catch (...) {
    owned_bytes_ -= sizeof(CoroutineDescriptor);
    throw;
  }
  return CoroutineId(static_cast<std::uint32_t>(coroutine_regions_.size() - 1U));
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitResumeCoroutine(
    CoroutineId coroutine, Label exhausted_target, std::optional<RegisterId> first_destination) {
  if (auto checked = CheckLabel(exhausted_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingResumeCoroutine{
      .coroutine = coroutine, .target = exhausted_target, .first_destination = first_destination});
}

ProgramResult<void> ProgramBuilder::SetExecutionMetadata(
    ProgramStatementKind statement_kind, ProgramTransactionAccess transaction_access,
    ProgramRollbackMode rollback_mode, MutationResultMetadata mutation_result,
    ProgramWriteEffects write_effects) {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  input_.statement_kind = statement_kind;
  input_.transaction_access = transaction_access;
  input_.rollback_mode = rollback_mode;
  input_.write_effects = write_effects;
  input_.mutation_result = std::move(mutation_result);
  if (transaction_access == ProgramTransactionAccess::Write) {
    input_.requires_database_snapshot = true;
  }
  return {};
}

ProgramResult<void> ProgramBuilder::MarkMayAbort() {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  input_.write_effects.may_abort = true;
  return {};
}

ProgramResult<void> ProgramBuilder::RequireDatabaseSnapshot() {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  input_.requires_database_snapshot = true;
  return {};
}

ProgramResult<void> ProgramBuilder::ReserveInstructionCapacity(std::size_t count) {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  if (count > limits_.maximum_instructions || count > std::numeric_limits<std::uint32_t>::max() ||
      count > pending_.max_size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  pending_.reserve(count);
  return {};
}

ProgramResult<void> ProgramBuilder::ReserveLabelCapacity(std::size_t count) {
  if (auto usable = CheckUsable(); !usable) {
    return usable;
  }
  if (count > limits_.maximum_labels || count > std::numeric_limits<std::uint32_t>::max() ||
      count > label_addresses_.max_size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::LabelLimitExceeded));
  }
  label_addresses_.reserve(count);
  return {};
}

ProgramResult<Label> ProgramBuilder::CreateLabel() {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (label_addresses_.size() >= limits_.maximum_labels ||
      label_addresses_.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::LabelLimitExceeded));
  }
  ReserveBuilderAppend(label_addresses_);
  label_addresses_.push_back(kUnboundLabel);
  return Label(owner_, static_cast<std::uint32_t>(label_addresses_.size() - 1));
}

ProgramResult<void> ProgramBuilder::CheckUsable() const noexcept {
  if (owner_ == 0) {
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
  if (label.index_ >= label_addresses_.size()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InvalidLabel));
  }
  return {};
}

ProgramResult<void> ProgramBuilder::BindLabel(Label label) {
  if (auto checked = CheckLabel(label); !checked) {
    return checked;
  }
  if (label_addresses_[label.index_] != kUnboundLabel) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::LabelAlreadyBound));
  }
  label_addresses_[label.index_] = pending_.size();
  return {};
}

ProgramResult<InstructionAddress> ProgramBuilder::AppendPending(PendingInstruction instruction) {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  if (pending_.size() >= limits_.maximum_instructions ||
      pending_.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(MakeProgramError(ProgramErrorCode::InstructionLimitExceeded));
  }
  if (auto reserved = ReserveOwnedBytes(sizeof(Instruction)); !reserved) {
    return std::unexpected(reserved.error());
  }
  const auto address = InstructionAddress(static_cast<std::uint32_t>(pending_.size()));
  try {
    ReserveBuilderAppend(pending_);
    pending_.push_back(instruction);
  } catch (...) {
    owned_bytes_ -= sizeof(Instruction);
    throw;
  }
  return address;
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
  return AppendPending(PendingInstruction{instruction});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewind(CursorId cursor, Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingRewind{.cursor = cursor, .target = empty_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitFilterVirtualCursor(
    CursorId cursor, std::int32_t idx_num, std::optional<SymbolId> idx_str,
    RegisterId first_argument, std::uint16_t argument_count, Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingFilterVirtualCursor{
      .cursor = cursor,
      .idx_num = idx_num,
      .idx_str = idx_str.value_or(SymbolId{0}),
      .has_idx_str = idx_str.has_value(),
      .first_argument = first_argument,
      .argument_count = argument_count,
      .target = empty_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNext(CursorId cursor, Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNext{.cursor = cursor, .target = next_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitLast(CursorId cursor, Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingLast{.cursor = cursor, .target = empty_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitPrevious(CursorId cursor,
                                                               Label previous_target) {
  if (auto checked = CheckLabel(previous_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingPrevious{.cursor = cursor, .target = previous_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindRowIdList(RegisterId output,
                                                                      Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingRewindRowIdList{.output = output, .target = empty_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextRowIdList(RegisterId output,
                                                                    Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNextRowIdList{.output = output, .target = next_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindSorter(SorterId sorter,
                                                                   Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingRewindSorter{.sorter = sorter, .target = empty_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextSorter(SorterId sorter,
                                                                 Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNextSorter{.sorter = sorter, .target = next_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckTopN(TopNId top_n, RegisterId first_key,
                                                                std::uint32_t key_count,
                                                                Label rejected_target) {
  if (auto checked = CheckLabel(rejected_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingCheckTopN{
      .top_n = top_n,
      .first_key = first_key,
      .key_count = key_count,
      .target = rejected_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindTopN(TopNId top_n, Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingRewindTopN{.top_n = top_n, .target = empty_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextTopN(TopNId top_n, Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNextTopN{.top_n = top_n, .target = next_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindHashGroup(HashGroupId hash_group,
                                                                      Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingRewindHashGroup{.hash_group = hash_group, .target = empty_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextHashGroup(HashGroupId hash_group,
                                                                    Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNextHashGroup{.hash_group = hash_group, .target = next_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckHashJoin(HashJoinId hash_join,
                                                                    Label ready_target,
                                                                    Label empty_target) {
  if (auto checked = CheckLabel(ready_target); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingCheckHashJoin{
      .hash_join = hash_join,
      .ready_target = ready_target,
      .empty_target = empty_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitProbeHashJoin(HashJoinId hash_join,
                                                                    RegisterId first_key,
                                                                    std::uint32_t key_count,
                                                                    Label missing_target) {
  if (auto checked = CheckLabel(missing_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingProbeHashJoin{
      .hash_join = hash_join,
      .first_key = first_key,
      .key_count = key_count,
      .missing_target = missing_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextHashJoin(HashJoinId hash_join,
                                                                   Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNextHashJoin{.hash_join = hash_join, .next_target = next_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitInsertRelation(RelationId relation,
                                                                     RegisterId first_value,
                                                                     std::uint32_t value_count,
                                                                     RelationInsertMode mode,
                                                                     Label duplicate_target) {
  if (auto checked = CheckLabel(duplicate_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingInsertRelation{
      .relation = relation,
      .first_value = first_value,
      .value_count = value_count,
      .mode = mode,
      .target = duplicate_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitContainsRelation(RelationId relation,
                                                                       RegisterId first_key,
                                                                       std::uint32_t key_count,
                                                                       Label found_target) {
  if (auto checked = CheckLabel(found_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingContainsRelation{
      .relation = relation,
      .first_key = first_key,
      .key_count = key_count,
      .target = found_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitRewindRelation(RelationId relation,
                                                                     Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingRewindRelation{.relation = relation, .target = empty_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextRelation(RelationId relation,
                                                                   Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNextRelation{.relation = relation, .target = next_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitPopRelation(RelationId relation,
                                                                  RegisterId first_output,
                                                                  std::uint32_t output_count,
                                                                  Label empty_target) {
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingPopRelation{
      .relation = relation,
      .first_output = first_output,
      .output_count = output_count,
      .target = empty_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckRelationLookup(RelationId relation,
                                                                          Label ready_target,
                                                                          Label empty_target) {
  if (auto checked = CheckLabel(ready_target); !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = CheckLabel(empty_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingCheckRelationLookup{
      .relation = relation,
      .ready_target = ready_target,
      .empty_target = empty_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckRelationMembership(RelationId relation,
                                                                              Label ready_target) {
  if (auto checked = CheckLabel(ready_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(
      PendingCheckRelationMembership{.relation = relation, .ready_target = ready_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitProbeRelationMembership(RelationId relation,
                                                                              RegisterId key,
                                                                              Label found_target,
                                                                              Label missing_target,
                                                                              Label null_target) {
  for (const Label target : {found_target, missing_target, null_target}) {
    if (auto checked = CheckLabel(target); !checked) {
      return std::unexpected(checked.error());
    }
  }
  return AppendPending(PendingProbeRelationMembership{
      .relation = relation,
      .key = key,
      .found_target = found_target,
      .missing_target = missing_target,
      .null_target = null_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitSeekRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label missing_target) {
  if (auto checked = CheckLabel(missing_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingSeekRelationPrefix{
      .cursor = cursor,
      .first_key = first_key,
      .key_count = key_count,
      .target = missing_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitNextRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label next_target) {
  if (auto checked = CheckLabel(next_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingNextRelationPrefix{
      .cursor = cursor,
      .first_key = first_key,
      .key_count = key_count,
      .target = next_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitSeekRowId(CursorId cursor, RegisterId key,
                                                                Label missing_target,
                                                                RowIdSeekMode mode) {
  if (auto checked = CheckLabel(missing_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(
      PendingSeekRowId{.cursor = cursor, .key = key, .target = missing_target, .mode = mode});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitSeekIndex(CursorId cursor,
                                                                RegisterId first_key,
                                                                std::uint32_t key_count,
                                                                Label missing_target,
                                                                IndexSeekMode mode) {
  if (auto checked = CheckLabel(missing_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingSeekIndex{
      .cursor = cursor,
      .first_key = first_key,
      .key_count = key_count,
      .target = missing_target,
      .mode = mode,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckIndexRange(CursorId cursor,
                                                                      RegisterId first_key,
                                                                      std::uint32_t key_count,
                                                                      Label end_target,
                                                                      IndexRangeEndMode mode) {
  if (auto checked = CheckLabel(end_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingCheckIndexRange{
      .cursor = cursor,
      .first_key = first_key,
      .key_count = key_count,
      .target = end_target,
      .mode = mode,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitDeleteCurrentTable(CursorId cursor,
                                                                         Label exhausted_target) {
  if (auto checked = CheckLabel(exhausted_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingDeleteCurrentTable{.cursor = cursor, .target = exhausted_target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitCheckRowIdExists(
    WriteCursorId cursor, RegisterId rowid, std::optional<RegisterId> ignored_rowid,
    Label not_found_target) {
  if (auto checked = CheckLabel(not_found_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingCheckRowIdExists{
      .cursor = cursor,
      .rowid = rowid,
      .ignored_rowid = ignored_rowid,
      .target = not_found_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitFindUniqueIndexConflict(
    WriteCursorId cursor, RegisterId first_key, std::optional<RegisterId> ignored_rowid,
    RegisterId conflict_rowid_output, Label no_conflict_target) {
  if (auto checked = CheckLabel(no_conflict_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingFindUniqueIndexConflict{
      .cursor = cursor,
      .first_key = first_key,
      .ignored_rowid = ignored_rowid,
      .conflict_rowid_output = conflict_rowid_output,
      .target = no_conflict_target,
  });
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitJump(Label target) {
  if (auto checked = CheckLabel(target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingJump{.target = target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitJumpIf(RegisterId input,
                                                             JumpCondition condition,
                                                             Label target) {
  if (auto checked = CheckLabel(target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingJumpIf{.input = input, .condition = condition, .target = target});
}

ProgramResult<InstructionAddress> ProgramBuilder::EmitOnce(OnceId site, Label already_seen_target) {
  if (auto checked = CheckLabel(already_seen_target); !checked) {
    return std::unexpected(checked.error());
  }
  return AppendPending(PendingOnce{.site = site, .target = already_seen_target});
}

ProgramResult<BytecodeProgram> ProgramBuilder::Build(
    std::vector<ResultColumnMetadata> result_columns) && {
  if (auto usable = CheckUsable(); !usable) {
    return std::unexpected(usable.error());
  }
  for (std::size_t index = 0; index < label_addresses_.size(); ++index) {
    if (label_addresses_[index] == kUnboundLabel) {
      return std::unexpected(
          ErrorAt(ProgramErrorCode::UnboundLabel, ProgramError::kNoInstruction, index));
    }
    if (label_addresses_[index] >= pending_.size()) {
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

  input_.instructions.reserve(pending_.size());
  const auto target = [&](Label label) {
    return InstructionAddress(static_cast<std::uint32_t>(label_addresses_[label.index_]));
  };
  input_.subroutines.reserve(subroutine_regions_.size());
  for (const PendingSubroutine& region : subroutine_regions_) {
    input_.subroutines.push_back(SubroutineDescriptor{
        .entry = target(region.entry),
        .end = InstructionAddress{target(region.last).value() + 1U},
        .kind = region.kind,
    });
  }
  input_.coroutines.reserve(coroutine_regions_.size());
  for (const PendingCoroutine& region : coroutine_regions_) {
    input_.coroutines.push_back(CoroutineDescriptor{
        .entry = target(region.entry),
        .end = InstructionAddress{target(region.last).value() + 1U},
        .first_output = region.first_output,
        .output_count = region.output_count,
        .kind = region.kind,
    });
  }
  for (const auto& pending : pending_) {
    input_.instructions.push_back(std::visit(
        [&](const auto& operation) -> Instruction {
          using Operation = std::decay_t<decltype(operation)>;
          if constexpr (std::is_same_v<Operation, Instruction>) {
            return operation;
          } else if constexpr (std::is_same_v<Operation, PendingResumeCoroutine>) {
            return ResumeCoroutineInstruction{.coroutine = operation.coroutine,
                                              .exhausted_target = target(operation.target),
                                              .first_destination = operation.first_destination};
          } else if constexpr (std::is_same_v<Operation, PendingRewind>) {
            return RewindInstruction{
                .cursor = operation.cursor,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingFilterVirtualCursor>) {
            return FilterVirtualCursorInstruction{
                .cursor = operation.cursor,
                .idx_num = operation.idx_num,
                .idx_str = operation.idx_str,
                .first_argument = operation.first_argument,
                .empty_target = target(operation.target),
                .argument_count = operation.argument_count,
                .has_idx_str = operation.has_idx_str,
            };
          } else if constexpr (std::is_same_v<Operation, PendingNext>) {
            return NextInstruction{
                .cursor = operation.cursor,
                .next_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingLast>) {
            return LastInstruction{
                .cursor = operation.cursor,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingPrevious>) {
            return PreviousInstruction{
                .cursor = operation.cursor,
                .previous_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingRewindRowIdList>) {
            return RewindRowIdListInstruction{
                .output = operation.output,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingNextRowIdList>) {
            return NextRowIdListInstruction{
                .output = operation.output,
                .next_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingRewindSorter>) {
            return RewindSorterInstruction{
                .sorter = operation.sorter,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingNextSorter>) {
            return NextSorterInstruction{
                .sorter = operation.sorter,
                .next_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingCheckTopN>) {
            return CheckTopNInstruction{
                .top_n = operation.top_n,
                .first_key = operation.first_key,
                .key_count = operation.key_count,
                .rejected_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingRewindTopN>) {
            return RewindTopNInstruction{
                .top_n = operation.top_n,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingNextTopN>) {
            return NextTopNInstruction{
                .top_n = operation.top_n,
                .next_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingRewindHashGroup>) {
            return RewindHashGroupInstruction{
                .hash_group = operation.hash_group,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingNextHashGroup>) {
            return NextHashGroupInstruction{
                .hash_group = operation.hash_group,
                .next_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingCheckHashJoin>) {
            return CheckHashJoinInstruction{
                .hash_join = operation.hash_join,
                .ready_target = target(operation.ready_target),
                .empty_target = target(operation.empty_target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingProbeHashJoin>) {
            return ProbeHashJoinInstruction{
                .hash_join = operation.hash_join,
                .first_key = operation.first_key,
                .key_count = operation.key_count,
                .missing_target = target(operation.missing_target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingNextHashJoin>) {
            return NextHashJoinInstruction{
                .hash_join = operation.hash_join,
                .next_target = target(operation.next_target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingInsertRelation>) {
            return InsertRelationInstruction{
                .relation = operation.relation,
                .first_value = operation.first_value,
                .value_count = operation.value_count,
                .mode = operation.mode,
                .duplicate_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingContainsRelation>) {
            return ContainsRelationInstruction{
                .relation = operation.relation,
                .first_key = operation.first_key,
                .key_count = operation.key_count,
                .found_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingRewindRelation>) {
            return RewindRelationInstruction{
                .relation = operation.relation,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingNextRelation>) {
            return NextRelationInstruction{
                .relation = operation.relation,
                .next_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingPopRelation>) {
            return PopRelationInstruction{
                .relation = operation.relation,
                .first_output = operation.first_output,
                .output_count = operation.output_count,
                .empty_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingCheckRelationLookup>) {
            return CheckRelationLookupInstruction{
                .relation = operation.relation,
                .ready_target = target(operation.ready_target),
                .empty_target = target(operation.empty_target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingCheckRelationMembership>) {
            return CheckRelationMembershipInstruction{
                .relation = operation.relation,
                .ready_target = target(operation.ready_target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingProbeRelationMembership>) {
            return ProbeRelationMembershipInstruction{
                .relation = operation.relation,
                .key = operation.key,
                .found_target = target(operation.found_target),
                .missing_target = target(operation.missing_target),
                .null_target = target(operation.null_target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingSeekRelationPrefix>) {
            return SeekRelationPrefixInstruction{
                .cursor = operation.cursor,
                .first_key = operation.first_key,
                .key_count = operation.key_count,
                .missing_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingNextRelationPrefix>) {
            return NextRelationPrefixInstruction{
                .cursor = operation.cursor,
                .first_key = operation.first_key,
                .key_count = operation.key_count,
                .next_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingSeekRowId>) {
            return SeekRowIdInstruction{
                .cursor = operation.cursor,
                .key = operation.key,
                .missing_target = target(operation.target),
                .mode = operation.mode,
            };
          } else if constexpr (std::is_same_v<Operation, PendingSeekIndex>) {
            return SeekIndexInstruction{
                .cursor = operation.cursor,
                .first_key = operation.first_key,
                .key_count = operation.key_count,
                .missing_target = target(operation.target),
                .mode = operation.mode,
            };
          } else if constexpr (std::is_same_v<Operation, PendingCheckIndexRange>) {
            return CheckIndexRangeInstruction{
                .cursor = operation.cursor,
                .first_key = operation.first_key,
                .key_count = operation.key_count,
                .end_target = target(operation.target),
                .mode = operation.mode,
            };
          } else if constexpr (std::is_same_v<Operation, PendingDeleteCurrentTable>) {
            return DeleteCurrentTableInstruction{
                .cursor = operation.cursor,
                .exhausted_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingCheckRowIdExists>) {
            return CheckRowIdExistsInstruction{
                .cursor = operation.cursor,
                .rowid = operation.rowid,
                .ignored_rowid = operation.ignored_rowid,
                .not_found_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingFindUniqueIndexConflict>) {
            return FindUniqueIndexConflictInstruction{
                .cursor = operation.cursor,
                .first_key = operation.first_key,
                .ignored_rowid = operation.ignored_rowid,
                .conflict_rowid_output = operation.conflict_rowid_output,
                .no_conflict_target = target(operation.target),
            };
          } else if constexpr (std::is_same_v<Operation, PendingJump>) {
            return JumpInstruction{.target = target(operation.target)};
          } else if constexpr (std::is_same_v<Operation, PendingOnce>) {
            return OnceInstruction{.site = operation.site,
                                   .already_seen_target = target(operation.target)};
          } else {
            static_assert(std::is_same_v<Operation, PendingJumpIf>);
            return JumpIfInstruction{
                .condition = operation.condition,
                .input = operation.input,
                .target = target(operation.target),
            };
          }
        },
        pending));
  }
  input_.result_columns = std::move(result_columns);
  return BytecodeProgram::Create(std::move(input_), limits_);
}

}  // namespace modern_sqlite
