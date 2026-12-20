#ifndef MODERN_SQLITE_BYTECODE_PROGRAM_HPP_
#define MODERN_SQLITE_BYTECODE_PROGRAM_HPP_

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/bytecode/descriptors.hpp"
#include "modern_sqlite/bytecode/instructions.hpp"
#include "modern_sqlite/runtime/result_column_metadata.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {

struct ProgramInput {
  SchemaVersionRequirement schema_version;
  ProgramStatementKind statement_kind = ProgramStatementKind::Select;
  ProgramTransactionAccess transaction_access = ProgramTransactionAccess::Read;
  ProgramRollbackMode rollback_mode = ProgramRollbackMode::TransactionScope;
  ProgramWriteEffects write_effects{};
  MutationResultMetadata mutation_result{};
  std::uint32_t register_count = 0;
  std::uint32_t parameter_count = 0;
  std::uint32_t once_site_count = 0;
  bool requires_database_snapshot = false;
  std::vector<SqlValue> constants;
  std::vector<std::string> symbols;
  std::vector<ReadCursorDescriptor> cursors;
  std::vector<WriteCursorDescriptor> write_cursors;
  std::vector<OrderingRecordDescriptor> sorters;
  std::vector<OrderingRecordDescriptor> top_ns;
  std::vector<HashGroupDescriptor> hash_groups;
  std::vector<HashJoinDescriptor> hash_joins;
  std::vector<OrderingRecordDescriptor> relations;
  std::vector<RecordComparisonDescriptor> record_comparisons;
  std::vector<ResultColumnMetadata> result_columns;
  std::vector<Instruction> instructions;
  std::vector<AggregateDescriptor> aggregates;
  std::vector<WindowDescriptor> windows;
  std::vector<ConflictDeleteDescriptor> conflict_deletes;
  std::vector<SubroutineDescriptor> subroutines;
  std::vector<CoroutineDescriptor> coroutines;
};

struct ProgramLimits {
  std::size_t maximum_instructions = 250'000'000;
  std::size_t maximum_registers = 1'000'000;
  std::size_t maximum_cursors = 100'000;
  std::size_t maximum_sorters = 100'000;
  std::size_t maximum_top_ns = 100'000;
  std::size_t maximum_hash_groups = 100'000;
  std::size_t maximum_hash_joins = 100'000;
  std::size_t maximum_relations = 100'000;
  std::size_t maximum_record_comparisons = 100'000;
  std::size_t maximum_parameters = 32'766;
  std::size_t maximum_constants = 1'000'000;
  std::size_t maximum_symbols = 1'000'000;
  std::size_t maximum_result_columns = 2'000;
  std::size_t maximum_labels = 10'000'000;
  std::size_t maximum_owned_bytes = 1'000'000'000;
  std::size_t maximum_analysis_words = 16'000'000;
  std::size_t maximum_analysis_edge_words = 250'000'000;
  std::size_t maximum_aggregates = 100'000;
};

enum class ProgramErrorCode : std::uint8_t {
  EmptyProgram,
  InstructionLimitExceeded,
  RegisterLimitExceeded,
  CursorLimitExceeded,
  SorterLimitExceeded,
  TopNLimitExceeded,
  RelationLimitExceeded,
  RecordComparisonLimitExceeded,
  ParameterLimitExceeded,
  ConstantLimitExceeded,
  SymbolLimitExceeded,
  ResultColumnLimitExceeded,
  LabelLimitExceeded,
  OwnedBytesLimitExceeded,
  AnalysisLimitExceeded,
  AnalysisWorkLimitExceeded,
  InvalidRootPage,
  InvalidCursorDescriptor,
  InvalidExecutionMetadata,
  InvalidRegister,
  InvalidRegisterRange,
  InvalidParameter,
  InvalidConstant,
  InvalidSymbol,
  InvalidCursor,
  InvalidSorter,
  InvalidTopN,
  InvalidRelation,
  InvalidRecordComparison,
  InvalidOrderingDescriptor,
  InvalidField,
  InvalidBranchTarget,
  InvalidEnumValue,
  InvalidText,
  ResultShapeMismatch,
  BranchRequiresLabel,
  InvalidBuilder,
  ForeignLabel,
  InvalidLabel,
  LabelAlreadyBound,
  UnboundLabel,
  LabelTargetOutOfRange,
  UninitializedRegister,
  CursorAlreadyOpen,
  CursorAlreadyClosed,
  CursorNotOpen,
  CursorNotPositioned,
  CursorStateConflict,
  CapabilityAlreadyOpen,
  CapabilityAlreadyClosed,
  CapabilityNotOpen,
  CapabilityNotWriting,
  CapabilityNotPositioned,
  CapabilityStateConflict,
  TopNCandidatePending,
  TopNCandidateRequired,
  RowIdOperationRequiresRowIdTable,
  IndexOperationRequiresIndex,
  FallthroughPastEnd,
  UnreachableInstruction,
  AggregateLimitExceeded,
  InvalidAggregate,
  InvalidAggregateDescriptor,
  InvalidSubroutine,
  InvalidSubroutineDescriptor,
  RecursiveSubroutine,
  InvalidSubroutineControl,
  InvalidCoroutine,
  InvalidCoroutineDescriptor,
  InvalidCoroutineControl,
  UninitializedCoroutine,
  CoroutineStateConflict,
  CoroutineRegisterConflict,
  InvalidOnceSite,
  HashGroupLimitExceeded,
  InvalidHashGroup,
  InvalidHashGroupDescriptor,
  HashJoinLimitExceeded,
  InvalidHashJoin,
  InvalidHashJoinDescriptor,
};

struct ProgramError {
  static constexpr std::size_t kNoInstruction = static_cast<std::size_t>(-1);

  ProgramErrorCode code;
  std::size_t instruction = kNoInstruction;
  std::uint64_t detail = 0;

  [[nodiscard]] ErrorCode base_error_code() const noexcept;

  constexpr auto operator<=>(const ProgramError&) const noexcept = default;
};

template <typename T>
using ProgramResult = std::expected<T, ProgramError>;

struct ProgramVerificationMetrics {
  std::size_t owned_bytes = 0;
  std::size_t analysis_words = 0;
  std::size_t processed_edge_words = 0;
  std::size_t reachable_instruction_count = 0;
  std::size_t maximum_subroutine_depth = 0;

  constexpr auto operator<=>(const ProgramVerificationMetrics&) const noexcept = default;
};

// Static execution facts extracted during verification so VM init avoids redundant full scans.
struct ProgramExecutionSummary {
  std::uint64_t peek_single_row_cursor_mask = 0U;
  std::uint64_t compare_collation_mask = 0U;
  std::size_t max_constant_bytes = 0U;
  bool instruction_summary_valid = false;
  bool compare_collation_overflow = false;
  bool has_scalar_calls = false;
  bool has_max_constant_bytes = false;
  bool uses_extra_databases = false;

  constexpr bool operator==(const ProgramExecutionSummary&) const noexcept = default;
};

enum class ProgramVerificationMode : std::uint8_t {
  Full,
  TrustedInternalRelease,
};

[[nodiscard]] constexpr bool TrustedInternalReleaseBypassCompiledIn() noexcept {
#if !defined(NDEBUG) ||                                                         \
    (defined(MODERN_SQLITE_ENABLE_INSTRUMENTATION) &&                           \
     MODERN_SQLITE_ENABLE_INSTRUMENTATION != 0) ||                              \
    (defined(MODERN_SQLITE_TSAN_ENABLED) && MODERN_SQLITE_TSAN_ENABLED != 0) || \
    defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) ||            \
    defined(__SANITIZE_UNDEFINED__) || defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
  return false;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer) || __has_feature(undefined_behavior_sanitizer)
  return false;
#else
  return true;
#endif
#else
  return true;
#endif
}

struct EmissionCapacityHint {
  std::size_t instructions = 0;
  std::size_t labels = 0;
  std::size_t constants = 0;
  std::size_t symbols = 0;
  std::size_t cursors = 0;
  std::size_t write_cursors = 0;
  std::size_t aggregates = 0;
};

[[nodiscard]] ProgramResult<ProgramVerificationMetrics> VerifyProgram(const ProgramInput& input,
                                                                      ProgramLimits limits = {});

class BytecodeProgram final {
 public:
  BytecodeProgram(const BytecodeProgram&) = delete;
  BytecodeProgram& operator=(const BytecodeProgram&) = delete;
  BytecodeProgram(BytecodeProgram&&) noexcept = default;
  BytecodeProgram& operator=(BytecodeProgram&&) noexcept = default;
  ~BytecodeProgram() = default;

  [[nodiscard]] static ProgramResult<BytecodeProgram> Create(const ProgramInput& input,
                                                             ProgramLimits limits = {});
  [[nodiscard]] static ProgramResult<BytecodeProgram> Create(ProgramInput&& input,
                                                             ProgramLimits limits = {});

  [[nodiscard]] const SchemaVersionRequirement& schema_version() const noexcept {
    return input_.schema_version;
  }
  [[nodiscard]] ProgramStatementKind statement_kind() const noexcept {
    return input_.statement_kind;
  }
  [[nodiscard]] bool read_only() const noexcept {
    return input_.statement_kind == ProgramStatementKind::Select;
  }
  [[nodiscard]] ProgramTransactionAccess transaction_access() const noexcept {
    return input_.transaction_access;
  }
  [[nodiscard]] ProgramRollbackMode rollback_mode() const noexcept { return input_.rollback_mode; }
  [[nodiscard]] ProgramWriteEffects write_effects() const noexcept { return input_.write_effects; }
  [[nodiscard]] bool uses_statement_journal() const noexcept {
    return input_.transaction_access == ProgramTransactionAccess::Write &&
           input_.write_effects.multi_write && input_.write_effects.may_abort;
  }
  [[nodiscard]] const MutationResultMetadata& mutation_result() const noexcept {
    return input_.mutation_result;
  }
  [[nodiscard]] std::uint32_t register_count() const noexcept { return input_.register_count; }
  [[nodiscard]] std::uint32_t parameter_count() const noexcept { return input_.parameter_count; }
  [[nodiscard]] std::uint32_t once_site_count() const noexcept { return input_.once_site_count; }
  [[nodiscard]] bool requires_database_snapshot() const noexcept {
    return input_.requires_database_snapshot;
  }
  [[nodiscard]] bool uses_extra_databases() const noexcept {
    return execution_summary_.uses_extra_databases;
  }
  [[nodiscard]] bool writes_database(std::uint16_t database_index) const noexcept;
  [[nodiscard]] std::optional<std::uint16_t> extra_write_database_index() const noexcept;
  [[nodiscard]] bool writes_main_database() const noexcept;
  [[nodiscard]] std::span<const SqlValue> constants() const noexcept { return input_.constants; }
  [[nodiscard]] std::span<const std::string> symbols() const noexcept { return input_.symbols; }
  [[nodiscard]] std::span<const ReadCursorDescriptor> cursors() const noexcept {
    return input_.cursors;
  }
  [[nodiscard]] std::span<const WriteCursorDescriptor> write_cursors() const noexcept {
    return input_.write_cursors;
  }
  [[nodiscard]] std::span<const OrderingRecordDescriptor> sorters() const noexcept {
    return input_.sorters;
  }
  [[nodiscard]] std::span<const OrderingRecordDescriptor> top_ns() const noexcept {
    return input_.top_ns;
  }
  [[nodiscard]] std::span<const HashGroupDescriptor> hash_groups() const noexcept {
    return input_.hash_groups;
  }
  [[nodiscard]] std::span<const HashJoinDescriptor> hash_joins() const noexcept {
    return input_.hash_joins;
  }
  [[nodiscard]] std::span<const OrderingRecordDescriptor> relations() const noexcept {
    return input_.relations;
  }
  [[nodiscard]] std::span<const RecordComparisonDescriptor> record_comparisons() const noexcept {
    return input_.record_comparisons;
  }
  [[nodiscard]] std::span<const ResultColumnMetadata> result_columns() const noexcept {
    return input_.result_columns;
  }
  [[nodiscard]] std::span<const Instruction> instructions() const noexcept {
    return input_.instructions;
  }
  [[nodiscard]] std::span<const AggregateDescriptor> aggregates() const noexcept {
    return input_.aggregates;
  }
  [[nodiscard]] std::span<const WindowDescriptor> windows() const noexcept {
    return input_.windows;
  }
  [[nodiscard]] std::span<const ConflictDeleteDescriptor> conflict_deletes() const noexcept {
    return input_.conflict_deletes;
  }
  [[nodiscard]] std::span<const SubroutineDescriptor> subroutines() const noexcept {
    return input_.subroutines;
  }
  [[nodiscard]] std::span<const CoroutineDescriptor> coroutines() const noexcept {
    return input_.coroutines;
  }
  [[nodiscard]] const ProgramVerificationMetrics& verification_metrics() const noexcept {
    return metrics_;
  }
  [[nodiscard]] const ProgramExecutionSummary& execution_summary() const noexcept {
    return execution_summary_;
  }

  [[nodiscard]] const SqlValue& constant(ConstantId id) const noexcept;
  [[nodiscard]] std::string_view symbol(SymbolId id) const noexcept;
  [[nodiscard]] const ReadCursorDescriptor& cursor(CursorId id) const noexcept;
  [[nodiscard]] const WriteCursorDescriptor& write_cursor(WriteCursorId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& sorter(SorterId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& top_n(TopNId id) const noexcept;
  [[nodiscard]] const HashGroupDescriptor& hash_group(HashGroupId id) const noexcept;
  [[nodiscard]] const HashJoinDescriptor& hash_join(HashJoinId id) const noexcept;
  [[nodiscard]] const OrderingRecordDescriptor& relation(RelationId id) const noexcept;
  [[nodiscard]] std::optional<CursorId> relation_borrower(RelationId id) const noexcept {
    return relation_borrowers_.empty() ? std::nullopt : relation_borrowers_[id.value()];
  }
  [[nodiscard]] const RecordComparisonDescriptor& record_comparison(
      RecordComparisonId id) const noexcept;
  [[nodiscard]] const Instruction& instruction(InstructionAddress address) const noexcept {
    return input_.instructions[address.value()];
  }
  [[nodiscard]] const AggregateDescriptor& aggregate(AggregateId id) const noexcept;
  [[nodiscard]] const WindowDescriptor& window(WindowId id) const noexcept;
  [[nodiscard]] const ConflictDeleteDescriptor& conflict_delete(ConflictDeleteId id) const noexcept;
  [[nodiscard]] const SubroutineDescriptor& subroutine(SubroutineId id) const noexcept;
  [[nodiscard]] const CoroutineDescriptor& coroutine(CoroutineId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_parent(CoroutineId id) const noexcept;
  [[nodiscard]] bool coroutine_contains(CoroutineId parent, CoroutineId child) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(CursorId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(SorterId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(TopNId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(HashGroupId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(HashJoinId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(RelationId id) const noexcept;
  [[nodiscard]] std::optional<CoroutineId> coroutine_owner(AggregateId id) const noexcept;

 private:
  friend class ProgramBuilder;
  friend class RecycledProgramStorage;
  struct ConstructTag final {
    explicit ConstructTag() = default;
  };

  [[nodiscard]] static ProgramResult<BytecodeProgram> CreateFromBuilder(
      ProgramInput&& input, ProgramLimits limits, bool reserved_instruction_capacity);
  [[nodiscard]] static ProgramResult<std::shared_ptr<BytecodeProgram>> CreateSharedFromBuilder(
      ProgramInput&& input, ProgramLimits limits, bool reserved_instruction_capacity);

 public:
  BytecodeProgram(ConstructTag, ProgramInput input, ProgramVerificationMetrics metrics,
                  std::vector<std::optional<CursorId>> relation_borrowers,
                  std::vector<std::optional<std::uint32_t>> coroutine_ownership,
                  ProgramExecutionSummary execution_summary = {}) noexcept
      : BytecodeProgram(std::move(input), metrics, std::move(relation_borrowers),
                        std::move(coroutine_ownership), execution_summary) {}

 private:
  BytecodeProgram(ProgramInput input, ProgramVerificationMetrics metrics,
                  std::vector<std::optional<CursorId>> relation_borrowers,
                  std::vector<std::optional<std::uint32_t>> coroutine_ownership,
                  ProgramExecutionSummary execution_summary = {}) noexcept
      : input_(std::move(input)),
        metrics_(metrics),
        execution_summary_(execution_summary),
        relation_borrowers_(std::move(relation_borrowers)),
        coroutine_ownership_(std::move(coroutine_ownership)) {}

  [[nodiscard]] std::optional<CoroutineId> coroutine_owner_at(std::size_t offset) const noexcept;

  ProgramInput input_;
  ProgramVerificationMetrics metrics_;
  ProgramExecutionSummary execution_summary_{};
  std::vector<std::optional<CursorId>> relation_borrowers_;
  std::vector<std::optional<std::uint32_t>> coroutine_ownership_;
};

class Label final {
 public:
  constexpr auto operator<=>(const Label&) const noexcept = default;

 private:
  friend class ProgramBuilder;

  constexpr Label(std::uint64_t owner, std::uint32_t index) noexcept
      : owner_(owner), index_(index) {}

  std::uint64_t owner_;
  std::uint32_t index_;
};

class ProgramBuilder final {
 public:
  ProgramBuilder(const ProgramBuilder&) = delete;
  ProgramBuilder& operator=(const ProgramBuilder&) = delete;
  ProgramBuilder(ProgramBuilder&& other) noexcept;
  ProgramBuilder& operator=(ProgramBuilder&& other) noexcept;
  ~ProgramBuilder() noexcept;

  [[nodiscard]] static ProgramResult<ProgramBuilder> Create(SchemaVersionRequirement schema_version,
                                                            ProgramResourceCounts resources,
                                                            ProgramLimits limits = {});
  [[nodiscard]] static ProgramResult<void> EmplaceInto(std::optional<ProgramBuilder>& target,
                                                       SchemaVersionRequirement schema_version,
                                                       ProgramResourceCounts resources,
                                                       ProgramLimits limits = {});

  [[nodiscard]] ProgramResult<RegisterId> AllocateRegisters(std::size_t count);
  [[nodiscard]] ProgramResult<OnceId> AddOnceSite();
  [[nodiscard]] ProgramResult<ConstantId> AddConstant(SqlValue value);
  [[nodiscard]] ProgramResult<SymbolId> AddSymbol(std::string symbol);
  [[nodiscard]] ProgramResult<CursorId> AddCursor(ReadCursorDescriptor cursor);
  [[nodiscard]] ProgramResult<WriteCursorId> AddWriteCursor(WriteCursorDescriptor cursor);
  [[nodiscard]] ProgramResult<SorterId> AddSorter(OrderingRecordDescriptor sorter);
  [[nodiscard]] ProgramResult<TopNId> AddTopN(OrderingRecordDescriptor top_n);
  [[nodiscard]] ProgramResult<HashGroupId> AddHashGroup(HashGroupDescriptor hash_group);
  [[nodiscard]] ProgramResult<HashJoinId> AddHashJoin(HashJoinDescriptor hash_join);
  [[nodiscard]] ProgramResult<RelationId> AddRelation(OrderingRecordDescriptor relation);
  [[nodiscard]] ProgramResult<RecordComparisonId> AddRecordComparison(
      RecordComparisonDescriptor comparison);
  [[nodiscard]] ProgramResult<AggregateId> AddAggregate(AggregateDescriptor aggregate);
  [[nodiscard]] ProgramResult<WindowId> AddWindow(WindowDescriptor window);
  [[nodiscard]] ProgramResult<ConflictDeleteId> AddConflictDelete(
      ConflictDeleteDescriptor descriptor);
  [[nodiscard]] ProgramResult<SubroutineId> AddSubroutine(
      Label entry, Label last, SubroutineKind kind = SubroutineKind::Value);
  [[nodiscard]] ProgramResult<CoroutineId> AddCoroutine(Label entry, Label last,
                                                        RegisterId first_output,
                                                        std::uint32_t output_count,
                                                        CoroutineKind kind = CoroutineKind::Value);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitResumeCoroutine(
      CoroutineId coroutine, Label exhausted_target,
      std::optional<RegisterId> first_destination = {});
  [[nodiscard]] ProgramResult<void> SetExecutionMetadata(
      ProgramStatementKind statement_kind, ProgramTransactionAccess transaction_access,
      ProgramRollbackMode rollback_mode, MutationResultMetadata mutation_result = {},
      ProgramWriteEffects write_effects = {});
  [[nodiscard]] ProgramResult<void> MarkMayAbort();
  [[nodiscard]] ProgramResult<void> RequireDatabaseSnapshot();
  [[nodiscard]] ProgramResult<void> ReserveInstructionCapacity(std::size_t count);
  [[nodiscard]] ProgramResult<void> ReserveLabelCapacity(std::size_t count);
  void HintEmissionCapacity(EmissionCapacityHint hint);
  [[nodiscard]] std::span<const std::string> symbols() const noexcept {
    return input_ != nullptr ? std::span<const std::string>{input_->symbols}
                             : std::span<const std::string>{};
  }

  [[nodiscard]] ProgramResult<Label> CreateLabel();
  [[nodiscard]] ProgramResult<void> BindLabel(Label label);
  [[nodiscard]] std::optional<Label> TryCreateLabelFast() noexcept {
    if (owner_ == 0U || input_ == nullptr || label_addresses_on_heap_ ||
        label_address_count_ >= kInlineLabelAddresses ||
        label_address_count_ >= limits_.maximum_labels) [[unlikely]] {
      return std::nullopt;
    }
    inline_label_addresses_[label_address_count_] = kUnboundLabel;
    return Label(owner_, static_cast<std::uint32_t>(label_address_count_++));
  }
  [[nodiscard]] bool TryBindLabelFast(Label label) noexcept {
    if (owner_ == 0U || input_ == nullptr || label_addresses_on_heap_ || label.owner_ != owner_ ||
        label.index_ >= label_address_count_ ||
        inline_label_addresses_[label.index_] != kUnboundLabel) [[unlikely]] {
      return false;
    }
    inline_label_addresses_[label.index_] = input_->instructions.size();
    return true;
  }
  [[nodiscard]] ProgramResult<InstructionAddress> Append(Instruction instruction);
  [[nodiscard]] bool CanFastAppendInsn() const noexcept { return fast_insn_remaining_ != 0U; }
  template <NonBranchInstructionOp Op>
  [[nodiscard]] bool TryAppendSimpleFast(Op&& op) noexcept {
    if (fast_insn_remaining_ == 0U) [[unlikely]] {
      return false;
    }
    --fast_insn_remaining_;
    owned_bytes_ += sizeof(Instruction);
    NoteSummaryForOp(op);
    input_->instructions.emplace_back(std::in_place_type<std::decay_t<Op>>, std::forward<Op>(op));
    return true;
  }
  template <typename Op>
  [[nodiscard]] bool TryAppendPatchedFast(Op&& op, Label target) noexcept {
    if (fast_insn_remaining_ == 0U || target.owner_ != owner_ ||
        target.index_ >= label_address_count_ || label_patches_on_heap_ ||
        label_patch_count_ >= kInlineLabelPatches) [[unlikely]] {
      return false;
    }
    const auto idx = static_cast<std::uint32_t>(input_->instructions.size());
    --fast_insn_remaining_;
    owned_bytes_ += sizeof(Instruction);
    NoteSummaryForOp(op);
    input_->instructions.emplace_back(std::in_place_type<std::decay_t<Op>>, std::forward<Op>(op));
    inline_label_patches_[label_patch_count_++] = {idx, target.index_, 0U};
    return true;
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewind(CursorId cursor, Label empty_target) {
    return EmitPatchedInline(
        RewindInstruction{.cursor = cursor, .empty_target = InstructionAddress{0}}, empty_target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitFilterVirtualCursor(
      CursorId cursor, std::int32_t idx_num, std::optional<SymbolId> idx_str,
      RegisterId first_argument, std::uint16_t argument_count, Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNext(CursorId cursor, Label next_target) {
    return EmitPatchedInline(
        NextInstruction{.cursor = cursor, .next_target = InstructionAddress{0}}, next_target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitLast(CursorId cursor, Label empty_target) {
    return EmitPatchedInline(
        LastInstruction{.cursor = cursor, .empty_target = InstructionAddress{0}}, empty_target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitPrevious(CursorId cursor,
                                                               Label previous_target) {
    return EmitPatchedInline(
        PreviousInstruction{.cursor = cursor, .previous_target = InstructionAddress{0}},
        previous_target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindRowIdList(RegisterId output,
                                                                      Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextRowIdList(RegisterId output,
                                                                    Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindSorter(SorterId sorter,
                                                                   Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextSorter(SorterId sorter,
                                                                 Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckTopN(TopNId top_n, RegisterId first_key,
                                                                std::uint32_t key_count,
                                                                Label rejected_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindTopN(TopNId top_n, Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextTopN(TopNId top_n, Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindHashGroup(HashGroupId hash_group,
                                                                      Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextHashGroup(HashGroupId hash_group,
                                                                    Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckHashJoin(HashJoinId hash_join,
                                                                    Label ready_target,
                                                                    Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitProbeHashJoin(HashJoinId hash_join,
                                                                    RegisterId first_key,
                                                                    std::uint32_t key_count,
                                                                    Label missing_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextHashJoin(HashJoinId hash_join,
                                                                   Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitInsertRelation(RelationId relation,
                                                                     RegisterId first_value,
                                                                     std::uint32_t value_count,
                                                                     RelationInsertMode mode,
                                                                     Label duplicate_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitContainsRelation(RelationId relation,
                                                                       RegisterId first_key,
                                                                       std::uint32_t key_count,
                                                                       Label found_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitRewindRelation(RelationId relation,
                                                                     Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextRelation(RelationId relation,
                                                                   Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitPopRelation(RelationId relation,
                                                                  RegisterId first_output,
                                                                  std::uint32_t output_count,
                                                                  Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckRelationLookup(RelationId relation,
                                                                          Label ready_target,
                                                                          Label empty_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckRelationMembership(RelationId relation,
                                                                              Label ready_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitProbeRelationMembership(RelationId relation,
                                                                              RegisterId key,
                                                                              Label found_target,
                                                                              Label missing_target,
                                                                              Label null_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitSeekRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label missing_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitNextRelationPrefix(CursorId cursor,
                                                                         RegisterId first_key,
                                                                         std::uint32_t key_count,
                                                                         Label next_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitSeekRowId(
      CursorId cursor, RegisterId key, Label missing_target,
      RowIdSeekMode mode = RowIdSeekMode::Equal) {
    return EmitPatchedInline(
        SeekRowIdInstruction{
            .cursor = cursor,
            .key = key,
            .missing_target = InstructionAddress{0},
            .mode = mode,
        },
        missing_target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitSeekIndex(
      CursorId cursor, RegisterId first_key, std::uint32_t key_count, Label missing_target,
      IndexSeekMode mode = IndexSeekMode::Equal) {
    return EmitPatchedInline(
        SeekIndexInstruction{
            .cursor = cursor,
            .first_key = first_key,
            .key_count = key_count,
            .missing_target = InstructionAddress{0},
            .mode = mode,
        },
        missing_target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckIndexRange(
      CursorId cursor, RegisterId first_key, std::uint32_t key_count, Label end_target,
      IndexRangeEndMode mode = IndexRangeEndMode::Inclusive) {
    return EmitPatchedInline(
        CheckIndexRangeInstruction{
            .cursor = cursor,
            .first_key = first_key,
            .key_count = key_count,
            .end_target = InstructionAddress{0},
            .mode = mode,
        },
        end_target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitDeleteCurrentTable(CursorId cursor,
                                                                         Label exhausted_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitCheckRowIdExists(
      WriteCursorId cursor, RegisterId rowid, std::optional<RegisterId> ignored_rowid,
      Label not_found_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitFindUniqueIndexConflict(
      WriteCursorId cursor, RegisterId first_key, std::optional<RegisterId> ignored_rowid,
      RegisterId conflict_rowid_output, Label no_conflict_target);
  [[nodiscard]] ProgramResult<InstructionAddress> EmitJump(Label target) {
    return EmitPatchedInline(JumpInstruction{.target = InstructionAddress{0}}, target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitJumpIf(RegisterId input,
                                                             JumpCondition condition,
                                                             Label target) {
    return EmitPatchedInline(
        JumpIfInstruction{.condition = condition, .input = input, .target = InstructionAddress{0}},
        target);
  }
  [[nodiscard]] ProgramResult<InstructionAddress> EmitOnce(OnceId site, Label already_seen_target);

 private:
  struct ConstructTag final {
    explicit ConstructTag() = default;
  };

 public:
  ProgramBuilder(ConstructTag, std::uint64_t owner, SchemaVersionRequirement schema_version,
                 ProgramResourceCounts resources, ProgramLimits limits,
                 std::shared_ptr<BytecodeProgram> borrowed_slot = nullptr,
                 std::unique_ptr<ProgramInput> owned_input = nullptr) noexcept
      : ProgramBuilder(owner, schema_version, resources, limits, std::move(borrowed_slot),
                       std::move(owned_input)) {}

  [[nodiscard]] ProgramResult<BytecodeProgram> Build(
      std::vector<ResultColumnMetadata> result_columns) &&;
  [[nodiscard]] ProgramResult<std::shared_ptr<BytecodeProgram>> BuildShared(
      std::vector<ResultColumnMetadata> result_columns) &&;

 private:
  friend class RecycledProgramStorage;
  struct ColdState;
  [[nodiscard]] static ProgramResult<void> EmplaceIntoWithSlot(
      std::optional<ProgramBuilder>& target, SchemaVersionRequirement schema_version,
      ProgramResourceCounts resources, ProgramLimits limits,
      std::shared_ptr<BytecodeProgram> borrowed_slot);
  [[nodiscard]] ProgramResult<void> PrepareForBuild(
      std::vector<ResultColumnMetadata> result_columns);
  [[nodiscard]] std::span<const std::size_t> BoundLabelAddresses() const noexcept;
  [[nodiscard]] ColdState& EnsureColdState();

  // Intentionally no default member initializers so inline_label_patches_ is not zeroed on
  // construction; every slot in [0, label_patch_count_) is written before being read.
  struct LabelPatch {
    std::uint32_t instruction_index;
    std::uint32_t label_index;
    std::uint8_t slot;
  };

  ProgramBuilder(std::uint64_t owner, SchemaVersionRequirement schema_version,
                 ProgramResourceCounts resources, ProgramLimits limits,
                 std::shared_ptr<BytecodeProgram> borrowed_slot,
                 std::unique_ptr<ProgramInput> owned_input) noexcept;

  template <typename Op>
  [[nodiscard]] ProgramResult<InstructionAddress> EmitPatchedInline(const Op& op, Label target) {
    if (TryAppendPatchedFast(op, target)) [[likely]] {
      return InstructionAddress(static_cast<std::uint32_t>(input_->instructions.size() - 1U));
    }
    return AppendPatched(op, target);
  }

  template <typename Op>
  void NoteSummaryForOp(const Op& op) noexcept {
    using Decayed = std::decay_t<Op>;
    if constexpr (std::is_same_v<Decayed, CompareInstruction>) {
      if (op.collation.value() < 64U) [[likely]] {
        compare_collation_mask_ |= (std::uint64_t{1} << op.collation.value());
      } else {
        compare_collation_overflow_ = true;
      }
    } else if constexpr (std::is_same_v<Decayed, CallScalarInstruction> ||
                         std::is_same_v<Decayed, CallColumnScalarInstruction>) {
      has_scalar_calls_ = true;
    } else if constexpr (std::is_same_v<Decayed, RewindInstruction> ||
                         std::is_same_v<Decayed, LastInstruction> ||
                         std::is_same_v<Decayed, NextInstruction> ||
                         std::is_same_v<Decayed, PreviousInstruction>) {
      if (op.cursor.value() < 64U) [[likely]] {
        peek_disqualified_mask_ |= (std::uint64_t{1} << op.cursor.value());
      }
    } else if constexpr (std::is_same_v<Decayed, SeekRowIdInstruction>) {
      if (op.mode != RowIdSeekMode::Equal && op.cursor.value() < 64U) {
        peek_disqualified_mask_ |= (std::uint64_t{1} << op.cursor.value());
      }
    } else if constexpr (std::is_same_v<Decayed, SeekTableRowIdInstruction>) {
      if (op.without_rowid_pk_count != 0U && op.cursor.value() < 64U) {
        peek_disqualified_mask_ |= (std::uint64_t{1} << op.cursor.value());
      }
    }
  }

  void NoteSummaryForInstruction(const Instruction& instruction) noexcept;

  [[nodiscard]] ProgramResult<void> CheckLabel(Label label) const noexcept;
  [[nodiscard]] ProgramResult<void> CheckUsable() const noexcept;
  [[nodiscard]] ProgramResult<InstructionAddress> AppendInstruction(const Instruction& instruction);
  [[nodiscard]] ProgramResult<InstructionAddress> AppendPatched(const Instruction& instruction,
                                                                Label target);
  [[nodiscard]] ProgramResult<InstructionAddress> AppendPatched2(const Instruction& instruction,
                                                                 Label target0, Label target1);
  [[nodiscard]] ProgramResult<InstructionAddress> AppendPatched3(const Instruction& instruction,
                                                                 Label target0, Label target1,
                                                                 Label target2);
  [[nodiscard]] ProgramResult<void> ReserveOwnedBytes(std::size_t bytes) noexcept;
  void RefreshFastInsnRemaining() noexcept;
  void ReserveLabelAddresses(std::size_t count);
  void PushLabelAddress(std::size_t address);
  void ReserveLabelPatches(std::size_t count);
  void PushLabelPatch(LabelPatch patch);

  static constexpr std::size_t kInlineLabelPatches = 32U;
  static constexpr std::size_t kInlineLabelAddresses = 32U;
  static constexpr std::size_t kUnboundLabel = std::numeric_limits<std::size_t>::max();

  std::uint64_t owner_;
  ProgramLimits limits_;
  std::size_t owned_bytes_ = 0;
  std::size_t fast_insn_remaining_ = 0;
  bool reserved_instruction_capacity_ = false;
  std::unique_ptr<ProgramInput> owned_input_;
  std::shared_ptr<BytecodeProgram> borrowed_slot_;
  ProgramInput* input_ = nullptr;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<LabelPatch, kInlineLabelPatches> inline_label_patches_;
  std::size_t label_patch_count_ = 0U;
  bool label_patches_on_heap_ = false;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<std::size_t, kInlineLabelAddresses> inline_label_addresses_;
  std::size_t label_address_count_ = 0U;
  bool label_addresses_on_heap_ = false;
  std::uint64_t peek_disqualified_mask_ = 0U;
  std::uint64_t compare_collation_mask_ = 0U;
  bool compare_collation_overflow_ = false;
  bool has_scalar_calls_ = false;
  std::unique_ptr<ColdState> cold_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_BYTECODE_PROGRAM_HPP_
