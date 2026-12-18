#include <chrono>
#include <cstdio>

#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::ApplyRealStorageAffinity;
using vm_detail::BitwiseAnd;
using vm_detail::BitwiseNot;
using vm_detail::BitwiseOr;
using vm_detail::ColumnFunctionConsumer;
using vm_detail::ConcatenationBytes;
using vm_detail::DispatchResult;
using vm_detail::EqualAsciiCaseInsensitive;
using vm_detail::LogicalBinary;
using vm_detail::LosslessRowId;
using vm_detail::NumericAsDouble;
using vm_detail::NumericAsInteger;
using vm_detail::ResolvedCall;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ShiftArguments;
using vm_detail::ShiftInteger;
using vm_detail::TruthValue;
using vm_detail::ValueByteSize;
using vm_detail::VmError;
}  // namespace

Vm::Impl::Impl(const BytecodeProgram& program, VmEnvironment environment, VmLimits limits)
    : program_(&program),
      functions_(environment.functions_),
      available_collations_(environment.collations_),
      virtual_tables_(environment.virtual_tables_),
      limits_(limits),
      registers_(program.register_count()),
      parameters_(program.parameter_count()),
      cursors_(program.cursors().size()),
      write_cursors_(program.write_cursors().size()),
      sorters_(program.sorters().size()),
      sorter_caches_(program.sorters().size()),
      top_ns_(program.top_ns().size()),
      hash_group_configs_(program.hash_groups().size()),
      hash_groups_(program.hash_groups().size()),
      hash_join_configs_(program.hash_joins().size()),
      hash_joins_(program.hash_joins().size()),
      relations_(program.relations().size()),
      relation_subtypes_(program.relations().size()),
      aggregates_(program.aggregates().size()),
      windows_(program.windows().size()),
      record_comparison_columns_(program.record_comparisons().size()),
      coroutines_(program.coroutines().size()),
      once_epochs_(program.once_site_count()),
      resolved_collations_(program.symbols().size(), nullptr) {
  if (!program.windows().empty()) [[unlikely]] {
    InitWindowSubtypeTracking();
  }
  has_cold_rebind_state_ = !write_cursors_.empty() || !sorters_.empty() || !top_ns_.empty() ||
                           !hash_groups_.empty() || !hash_joins_.empty() || !relations_.empty() ||
                           !windows_.empty() || !record_comparison_columns_.empty() ||
                           !coroutines_.empty();
  has_any_aux_capabilities_ = !sorters_.empty() || !top_ns_.empty() || !hash_groups_.empty() ||
                              !hash_joins_.empty() || !relations_.empty() || !aggregates_.empty();
}
Vm::Impl::~Impl() { ClearExecution(); }

void Vm::Impl::DetachForPool() noexcept {
  ClearExecution();
  fast_ops_constants_loaded_ = false;
  for (SqlValue& value : registers_) {
    if (value.type() != SqlValueType::Null || value.subtype() != 0U || value.has_pointer()) {
      SqlValueAccess::ClearForReuse(value);
    }
  }
  for (RuntimeCursor& rt : cursors_) {
    if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
      if (!recycled_table_cursor_.has_value()) {
        tbl->Close();
        recycled_table_cursor_ = std::move(*tbl);
      }
    } else if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
      if (!recycled_index_cursor_.has_value()) {
        idx->Close();
        recycled_index_cursor_ = std::move(*idx);
      }
    }
    rt.storage = std::monostate{};
    rt.closed_reusable = false;
  }
  for (SqlValue& value : parameters_) {
    if (value.type() != SqlValueType::Null || value.subtype() != 0U || value.has_pointer()) {
      SqlValueAccess::ClearForReuse(value);
    }
  }
  for (vm_detail::RuntimeWriteCursor& wrt : write_cursors_) {
    wrt.fast_root.Reset();
  }
  program_ = nullptr;
  database_ = nullptr;
  pager_ = nullptr;
  catalog_generation_.reset();
  writer_ = nullptr;
  active_write_session_ = nullptr;
  temporary_storage_ = nullptr;
  interrupt_flag_ = nullptr;
  progress_handler_ = nullptr;
  update_hook_ = nullptr;
  functions_ = nullptr;
  available_collations_ = {};
  virtual_tables_ = nullptr;
  last_validated_pager_ = nullptr;
  last_validated_temp_ = nullptr;
  pending_fast_error_.reset();
  if (!extra_databases_.empty()) {
    extra_databases_.clear();
  }
}

Status Vm::Impl::Rebind(const BytecodeProgram& program, VmEnvironment environment,
                        VmLimits limits) {
  if (program_ != nullptr) {
    DetachForPool();
  }
  program_ = &program;
  functions_ = environment.functions_;
  available_collations_ = environment.collations_;
  virtual_tables_ = environment.virtual_tables_;
  limits_ = limits;

  registers_.ResetPreservingCleared(program.register_count());
  parameters_.ResetPreservingCleared(program.parameter_count());

  const std::size_t new_cursor_count = program.cursors().size();
  const std::size_t old_cursor_count = cursors_.size();
  const std::size_t reused_cursors = std::min(old_cursor_count, new_cursor_count);
  for (std::size_t i = 0U; i < reused_cursors; ++i) {
    cursors_[i].ResetForProgramRebind();
  }
  cursors_.ResetPreservingCleared(new_cursor_count);

  const bool new_has_cold = !program.write_cursors().empty() || !program.sorters().empty() ||
                            !program.top_ns().empty() || !program.hash_groups().empty() ||
                            !program.hash_joins().empty() || !program.relations().empty() ||
                            !program.windows().empty() || !program.record_comparisons().empty() ||
                            !program.coroutines().empty();
  if (has_cold_rebind_state_ || new_has_cold) [[unlikely]] {
    const auto reset_vec = [](auto& vec, std::size_t target) {
      if (!vec.empty() || target != 0U) {
        vec.clear();
        if (target != 0U) {
          vec.resize(target);
        }
      }
    };
    reset_vec(write_cursors_, program.write_cursors().size());
    reset_vec(sorters_, program.sorters().size());
    reset_vec(sorter_caches_, program.sorters().size());
    reset_vec(top_ns_, program.top_ns().size());
    reset_vec(hash_group_configs_, program.hash_groups().size());
    reset_vec(hash_groups_, program.hash_groups().size());
    reset_vec(hash_join_configs_, program.hash_joins().size());
    reset_vec(hash_joins_, program.hash_joins().size());
    reset_vec(relations_, program.relations().size());
    reset_vec(relation_subtypes_, program.relations().size());
    reset_vec(windows_, program.windows().size());
    reset_vec(record_comparison_columns_, program.record_comparisons().size());
    reset_vec(coroutines_, program.coroutines().size());
    has_cold_rebind_state_ = new_has_cold;
  }
  aggregates_.ResetDefault(program.aggregates().size());
  once_epochs_.ResetValue(program.once_site_count(), 0U);
  resolved_collations_.ResetValue(program.symbols().size(), nullptr);
  if (!resolved_calls_.empty()) {
    resolved_calls_.clear();
  }
  if (!resolved_call_slots_.empty()) {
    resolved_call_slots_.clear();
  }
  if (!fast_ops_.ops.empty()) {
    fast_ops_.ops.clear();
  }
  if (!fast_ops_.orig_to_fast_pc.empty()) {
    fast_ops_.orig_to_fast_pc.clear();
  }
  if (!fast_ops_.hoisted_constants.empty()) {
    fast_ops_.hoisted_constants.clear();
  }
  if (!rowid_list_.empty()) {
    rowid_list_.clear();
  }
  if (!subroutine_continuations_.empty()) {
    subroutine_continuations_.clear();
  }
  if (!record_build_scratch_.empty()) {
    record_build_scratch_.clear();
  }

  progress_op_accum_ = 0U;
  deferred_sum_overflow_ = false;
  peek_single_row_active_count_ = 0U;
  fast_ops_loop_ticks_ = 0U;
  fast_ops_attempted_ = false;
  fast_ops_constants_loaded_ = false;
  record_options_ = {};
  state_ = VmState::Ready;
  failure_action_ = VmFailureAction::Abort;
  schema_expired_ = false;
  program_counter_ = 0U;
  invocation_epoch_ = 0U;
  row_first_ = 0U;
  row_count_ = 0U;
  executed_instruction_count_ = 0U;
  change_count_ = 0U;
  last_insert_rowid_event_.reset();
  execution_data_version_.reset();
  attached_data_version_.reset();
  column_cache_counter_ = 1U;
  fast_row_epoch_ = 1U;
  column_write_counter_ = 0U;
  cursor_invalidation_epoch_ = 0U;
  rowid_list_index_ = 0U;
  rowid_list_positioned_ = false;
  execution_dirty_ = false;
  has_last_table_leaf_hint_ = false;
  last_table_has_payload_ = false;

  if (!program.windows().empty()) [[unlikely]] {
    InitWindowSubtypeTracking();
  }
  has_any_aux_capabilities_ = !sorters_.empty() || !top_ns_.empty() || !hash_groups_.empty() ||
                              !hash_joins_.empty() || !relations_.empty() || !aggregates_.empty();
  Status initialized = Initialize();
  if (!initialized.has_value()) {
    DetachForPool();
    return initialized;
  }
  return {};
}
Status Vm::Impl::AttachExecutionContext(VmExecutionContext context) {
  if (state_ != VmState::Ready || pager_ != nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "execution context can only attach to a detached ready VM"));
  }
  if (context.pager_ == nullptr) {
    return std::unexpected(VmError(ErrorCode::Misuse, "VM execution context is incomplete"));
  }
  if (context.temporary_storage_ != nullptr &&
      !context.temporary_storage_->attached_to(*context.pager_)) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "temporary storage factory does not match the VM pager"));
  }
  if (program_->transaction_access() == ProgramTransactionAccess::Write &&
      context.writer_ == nullptr) {
    bool has_extra_writer = false;
    for (const VmAttachedDatabase& extra : context.extra_databases_) {
      if (extra.writer != nullptr) {
        has_extra_writer = true;
        break;
      }
    }
    if (!has_extra_writer) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "write bytecode requires a transaction writer"));
    }
  }
  const SchemaVersionRequirement expected = program_->schema_version();
  bool schema_fast_ok = false;
  if (context.catalog_generation_.has_value() &&
      *context.catalog_generation_ == expected.generation &&
      context.pager_->in_read_transaction()) {
    const DatabaseHeader* header = context.pager_->header();
    const std::uint32_t cookie = header == nullptr ? 0U : header->schema_cookie();
    const std::uint32_t fmt = header == nullptr ? 0U : header->schema_format();
    const std::uint32_t enc = header == nullptr ? 0U : header->text_encoding();
    if (cookie == expected.schema_cookie && fmt == 4U && enc == 1U) {
      schema_expired_ = false;
      record_options_.schema_format = DatabaseSchemaFormat::Four;
      schema_fast_ok = true;
    }
  }
  if (!schema_fast_ok) {
    Status schema = ValidateSchema(*context.pager_, context.catalog_generation_);
    if (!schema.has_value()) {
      return schema;
    }
  }
  database_ = context.database_;
  pager_ = context.pager_;
  catalog_generation_ = context.catalog_generation_;
  writer_ = context.writer_;
  temporary_storage_ = context.temporary_storage_;
  interrupt_flag_ = context.interrupt_flag_;
  progress_handler_ = context.progress_handler_;
  update_hook_ = context.update_hook_;
  progress_op_accum_ = 0U;
  extra_databases_.assign(context.extra_databases_.begin(), context.extra_databases_.end());
  attached_data_version_ = program_->requires_database_snapshot()
                               ? std::optional<std::uint64_t>{pager_->data_version()}
                               : std::nullopt;
  return {};
}
Status Vm::Impl::DetachExecutionContext() {
  if (pager_ == nullptr) {
    return std::unexpected(VmError(ErrorCode::Misuse, "VM execution context is not attached"));
  }
  if (state_ == VmState::Row || state_ == VmState::Running) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "cannot detach an executing or row-suspended VM"));
  }
  ClearExecution();
  pager_ = nullptr;
  database_ = nullptr;
  catalog_generation_.reset();
  writer_ = nullptr;
  temporary_storage_ = nullptr;
  interrupt_flag_ = nullptr;
  progress_handler_ = nullptr;
  update_hook_ = nullptr;
  progress_op_accum_ = 0U;
  extra_databases_.clear();
  attached_data_version_.reset();
  return {};
}
Status Vm::Impl::BindInt64(ParameterId parameter, std::int64_t value) {
  if (state_ != VmState::Ready) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "parameters can only be bound while the VM is ready"));
  }
  if (parameter.value() >= parameters_.size()) {
    return std::unexpected(VmError(ErrorCode::OutOfRange, "parameter ID is out of range"));
  }
  SqlValueAccess::SetInteger(parameters_[parameter.value()], value);
  return {};
}
Status Vm::Impl::Bind(ParameterId parameter, const SqlValue& value) {
  if (state_ != VmState::Ready) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "parameters can only be bound while the VM is ready"));
  }
  if (parameter.value() >= parameters_.size()) {
    return std::unexpected(VmError(ErrorCode::OutOfRange, "parameter ID is out of range"));
  }
  if (const auto iv = value.integer_value(); iv.has_value()) {
    SqlValueAccess::SetInteger(parameters_[parameter.value()], *iv);
    return {};
  }
  if (value.type() == SqlValueType::Null) {
    if (value.has_pointer()) {
      parameters_[parameter.value()] = value.Clone();
      return {};
    }
    SqlValueAccess::SetNull(parameters_[parameter.value()]);
    return {};
  }
  if (const auto rv = value.real_value(); rv.has_value()) {
    SqlValueAccess::SetReal(parameters_[parameter.value()], *rv);
    return {};
  }
  if (ValueByteSize(value) > limits_.maximum_value_bytes) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "bound value exceeds the VM value limit"));
  }
  const std::uint8_t st = value.subtype();
  SqlValue& dst = parameters_[parameter.value()];
  if (value.type() == SqlValueType::Text) [[likely]] {
    Status copied = SqlValueAccess::CopyText(dst, SqlValueAccess::Text(value));
    if (!copied.has_value()) {
      return copied;
    }
    if (st != 0U) {
      dst.set_subtype(st);
    }
    return {};
  }
  if (value.type() == SqlValueType::Blob) {
    Status copied = SqlValueAccess::CopyBlob(dst, SqlValueAccess::Blob(value));
    if (!copied.has_value()) {
      return copied;
    }
    if (st != 0U) {
      dst.set_subtype(st);
    }
    return {};
  }
  SqlValue replacement = value.Clone();
  dst = std::move(replacement);
  return {};
}
Status Vm::Impl::TransferBindingsFrom(Impl& source) {
  if (this == &source) {
    return std::unexpected(VmError(ErrorCode::Misuse, "binding owners must be distinct"));
  }
  if (state_ != VmState::Ready || source.state_ != VmState::Ready || pager_ != nullptr ||
      source.pager_ != nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "binding transfer requires detached ready VMs"));
  }
  if (parameters_.size() != source.parameters_.size()) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "binding transfer requires equal parameter counts"));
  }
  for (const SqlValue& value : source.parameters_) {
    if (ValueByteSize(value) > limits_.maximum_value_bytes) {
      return std::unexpected(
          VmError(ErrorCode::TooLarge, "transferred binding exceeds the VM value limit"));
    }
  }
  for (std::size_t index = 0; index < parameters_.size(); ++index) {
    parameters_[index] = std::move(source.parameters_[index]);
  }
  return {};
}
Status Vm::Impl::ClearBindings() {
  if (state_ != VmState::Ready) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "parameter bindings can only be cleared while the VM is ready"));
  }
  for (SqlValue& parameter : parameters_) {
    parameter = {};
  }
  return {};
}
Status Vm::Impl::Reset() {
  if (state_ == VmState::Running) {
    return std::unexpected(VmError(ErrorCode::Misuse, "cannot reset a running VM"));
  }
  pending_fast_error_.reset();
  deferred_sum_overflow_ = false;
  if (state_ == VmState::Done && pager_ == nullptr && !execution_dirty_ && rowid_list_.empty()) {
    program_counter_ = 0;
    executed_instruction_count_ = 0;
    change_count_ = 0;
    last_insert_rowid_event_.reset();
    state_ = VmState::Ready;
    failure_action_ = VmFailureAction::Abort;
    return {};
  }
  ClearExecution();
  program_counter_ = 0;
  executed_instruction_count_ = 0;
  change_count_ = 0;
  last_insert_rowid_event_.reset();
  rowid_list_.clear();
  rowid_list_index_ = 0;
  rowid_list_positioned_ = false;
  state_ = VmState::Ready;
  failure_action_ = VmFailureAction::Abort;
  database_ = nullptr;
  pager_ = nullptr;
  catalog_generation_.reset();
  writer_ = nullptr;
  temporary_storage_ = nullptr;
  interrupt_flag_ = nullptr;
  progress_handler_ = nullptr;
  update_hook_ = nullptr;
  progress_op_accum_ = 0U;
  attached_data_version_.reset();
  return {};
}
std::span<const SqlValue> Vm::Impl::row() const noexcept {
  if (state_ != VmState::Row || row_count_ == 0U) {
    return {};
  }
  return std::span<const SqlValue>{registers_}.subspan(row_first_, row_count_);
}
std::span<const SqlValue> Vm::Impl::bindings() const noexcept { return parameters_; }
Result<VmStep> Vm::Impl::Fail(Error error) noexcept {
  ClearExecution();
  state_ = VmState::Error;
  return std::unexpected(std::move(error));
}
void Vm::Impl::FailForException() noexcept {
  ClearExecution();
  state_ = VmState::Error;
}
Result<const Collation*> Vm::Impl::RegisteredCollation(std::string_view name) const {
  for (const Collation* collation : available_collations_) {
    if (EqualAsciiCaseInsensitive(name, collation->name())) {
      return collation;
    }
  }
  return std::unexpected(VmError(ErrorCode::Generic, "required collation is not registered"));
}
Result<const Collation*> Vm::Impl::ResolveCollation(SymbolId symbol) {
  const std::size_t index = symbol.value();
  if (resolved_collations_[index] != nullptr) {
    return resolved_collations_[index];
  }
  auto collation = RegisteredCollation(program_->symbol(symbol));
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  resolved_collations_[index] = *collation;
  return *collation;
}
const Collation& Vm::Impl::CollationFor(SymbolId symbol) const noexcept {
  return *resolved_collations_[symbol.value()];
}
Result<IndexComparisonInfo> Vm::Impl::RuntimeIndexInfo(
    std::span<const IndexColumnMetadata> metadata, std::size_t key_field_count, bool creating) const
    try {
  const bool legacy = creating && record_options_.schema_format != DatabaseSchemaFormat::Four;
  const IndexKeyShape shape{.key_field_count = key_field_count, .all_field_count = metadata.size()};
  constexpr std::size_t kStackColumns = 8U;
  if (metadata.size() <= kStackColumns) [[likely]] {
    std::array<IndexColumnOrder, kStackColumns> stack_cols{};
    for (std::size_t i = 0U; i < metadata.size(); ++i) {
      const IndexColumnMetadata& column = metadata[i];
      const bool descending = !legacy && column.order == BytecodeSortOrder::Descending;
      stack_cols[i] = IndexColumnOrder{
          CollationFor(column.collation),
          descending ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
          descending ? IndexNullPlacement::Last : IndexNullPlacement::First,
      };
    }
    return IndexComparisonInfo::CopyOf(
        std::span<const IndexColumnOrder>{stack_cols.data(), metadata.size()}, shape);
  }
  std::vector<IndexColumnOrder> columns;
  columns.reserve(metadata.size());
  for (const IndexColumnMetadata& column : metadata) {
    const bool descending = !legacy && column.order == BytecodeSortOrder::Descending;
    columns.emplace_back(
        CollationFor(column.collation),
        descending ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
        descending ? IndexNullPlacement::Last : IndexNullPlacement::First);
  }
  return IndexComparisonInfo::CopyOf(columns, shape);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}
IndexColumnOrder Vm::Impl::RuntimeOrderingColumn(const OrderingColumnMetadata& column,
                                                 bool legacy_index) const noexcept {
  return IndexColumnOrder{
      CollationFor(column.collation),
      legacy_index ? IndexSortDirection::Ascending : column.order,
      legacy_index ? IndexNullPlacement::First : column.null_placement,
  };
}
std::vector<IndexColumnOrder> Vm::Impl::RuntimeOrderingColumns(
    std::span<const OrderingColumnMetadata> metadata, bool legacy_index) const {
  std::vector<IndexColumnOrder> columns;
  columns.reserve(metadata.size());
  for (const OrderingColumnMetadata& column : metadata) {
    columns.push_back(RuntimeOrderingColumn(column, legacy_index));
  }
  return columns;
}
RecordSorterDescriptor Vm::Impl::RuntimeOrderingDescriptor(
    const OrderingRecordDescriptor& descriptor) const {
  RecordSorterDescriptor runtime{
      .field_count = descriptor.field_count,
      .key_field_count = descriptor.key_field_count,
  };
  const bool legacy_index = descriptor.index_refill_cursor.has_value() &&
                            record_options_.schema_format != DatabaseSchemaFormat::Four;
  runtime.key_columns = RuntimeOrderingColumns(descriptor.key_columns, legacy_index);
  runtime.record_options = record_options_;
  return runtime;
}
EphemeralRelationDescriptor Vm::Impl::RuntimeRelationDescriptor(
    const OrderingRecordDescriptor& descriptor) const {
  const bool materialized = descriptor.relation_purpose == RelationPurpose::Materialized;
  const bool queue = descriptor.relation_purpose == RelationPurpose::Queue;
  EphemeralRelationDescriptor runtime{
      .field_count = (materialized || queue) ? descriptor.field_count + 1U : descriptor.field_count,
      .key_field_count = descriptor.key_field_count,
      .purpose =
          (descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
           descriptor.relation_purpose == RelationPurpose::ScopedMembership)
              ? EphemeralRelationPurpose::ReusableMembership
              : (descriptor.relation_purpose == RelationPurpose::Lookup
                     ? EphemeralRelationPurpose::Lookup
                     : (descriptor.relation_purpose == RelationPurpose::OrderedLookup
                            ? EphemeralRelationPurpose::OrderedLookup
                            : (materialized ? EphemeralRelationPurpose::Materialized
                                            : (queue ? EphemeralRelationPurpose::Queue
                                                     : EphemeralRelationPurpose::Membership)))),
      .track_nulls = descriptor.track_nulls,
      .prefer_in_memory_hash = descriptor.relation_purpose == RelationPurpose::Membership ||
                               descriptor.relation_purpose == RelationPurpose::ReusableMembership ||
                               descriptor.relation_purpose == RelationPurpose::ScopedMembership ||
                               descriptor.relation_purpose == RelationPurpose::Materialized ||
                               descriptor.relation_purpose == RelationPurpose::OrderedLookup ||
                               (descriptor.relation_purpose == RelationPurpose::Queue &&
                                descriptor.key_field_count == 1U) ||
                               (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0 &&
                                descriptor.relation_purpose == RelationPurpose::Lookup),
      .prefer_typed_rows = materialized,
  };
  runtime.key_columns = RuntimeOrderingColumns(descriptor.key_columns);
  runtime.record_options = record_options_;
  return runtime;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const LoadConstantInstruction& operation) {
  SqlValueAccess::BorrowStable(registers_[operation.output.value()],
                               program_->constant(operation.constant));
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const LoadParameterInstruction& operation) {
  SqlValueAccess::BorrowStable(registers_[operation.output.value()],
                               parameters_[operation.parameter.value()]);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CurrentTimeInstruction& operation) {
  const auto now = std::chrono::system_clock::now();
  const auto days = std::chrono::floor<std::chrono::days>(now);
  const std::chrono::year_month_day ymd{days};
  const std::chrono::hh_mm_ss<std::chrono::seconds> hms{
      std::chrono::floor<std::chrono::seconds>(now - days)};
  std::array<char, 32> buffer{};
  int written = 0;
  const int year = static_cast<int>(ymd.year());
  const unsigned month = static_cast<unsigned>(ymd.month());
  const unsigned day = static_cast<unsigned>(ymd.day());
  const auto hours = static_cast<long long>(hms.hours().count());
  const auto minutes = static_cast<long long>(hms.minutes().count());
  const auto seconds = static_cast<long long>(hms.seconds().count());
  switch (operation.kind) {
    case CurrentTimeKind::Date:
      written = std::snprintf(buffer.data(), buffer.size(), "%04d-%02u-%02u", year, month, day);
      break;
    case CurrentTimeKind::Time:
      written = std::snprintf(buffer.data(), buffer.size(), "%02lld:%02lld:%02lld", hours, minutes,
                              seconds);
      break;
    case CurrentTimeKind::Timestamp:
      written = std::snprintf(buffer.data(), buffer.size(), "%04d-%02u-%02u %02lld:%02lld:%02lld",
                              year, month, day, hours, minutes, seconds);
      break;
  }
  if (written <= 0 || static_cast<std::size_t>(written) >= buffer.size()) {
    return std::unexpected(VmError(ErrorCode::Internal, "failed to format current UTC timestamp"));
  }
  return SetRegister(operation.output,
                     SqlValue::Text(std::string(buffer.data(), static_cast<std::size_t>(written))));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const HaltConstraintInstruction& operation) {
  switch (operation.action) {
    case BytecodeConflictAction::Abort:
      failure_action_ = VmFailureAction::Abort;
      break;
    case BytecodeConflictAction::Rollback:
      failure_action_ = VmFailureAction::Rollback;
      break;
    case BytecodeConflictAction::Fail:
      failure_action_ = VmFailureAction::Fail;
      break;
    case BytecodeConflictAction::Ignore:
      failure_action_ = VmFailureAction::Ignore;
      break;
  }
  const SqlValue& msg_val = program_->constant(operation.message);
  std::string message{"constraint failed"};
  if (const auto text = msg_val.text_value(); text.has_value()) {
    message.assign(text->bytes());
  }
  return std::unexpected(VmError(ErrorCode::Constraint, std::move(message)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RaiseInstruction& operation) {
  switch (operation.action) {
    case BytecodeConflictAction::Ignore:
      failure_action_ = VmFailureAction::Ignore;
      return std::unexpected(VmError(ErrorCode::Constraint, "RAISE(IGNORE)"));
    case BytecodeConflictAction::Abort:
      failure_action_ = VmFailureAction::Abort;
      break;
    case BytecodeConflictAction::Rollback:
      failure_action_ = VmFailureAction::Rollback;
      break;
    case BytecodeConflictAction::Fail:
      failure_action_ = VmFailureAction::Fail;
      break;
  }
  std::string message{"constraint failed"};
  if (operation.message.has_value()) {
    const SqlValue& raw = Register(*operation.message);
    if (raw.type() != SqlValueType::Null) {
      const SqlValue text_val = CastValue(raw.Clone(), CastTarget::Text);
      if (const auto text = text_val.text_value(); text.has_value()) {
        message.assign(text->bytes());
      }
    }
  }
  return std::unexpected(VmError(ErrorCode::Constraint, std::move(message)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const StrictTypeCheckInstruction& operation) {
  const SqlValue& val = Register(operation.value);
  if (val.type() == SqlValueType::Null || operation.type == StrictColumnType::Any) {
    return std::nullopt;
  }
  bool valid = false;
  switch (operation.type) {
    case StrictColumnType::Int:
      valid = (val.type() == SqlValueType::Integer);
      break;
    case StrictColumnType::Real:
      if (val.type() == SqlValueType::Integer) {
        if (const auto iv = val.integer_value(); iv.has_value()) {
          return SetRegister(operation.value, SqlValue::Real(static_cast<double>(*iv)));
        }
        valid = true;
      } else {
        valid = (val.type() == SqlValueType::Real);
      }
      break;
    case StrictColumnType::Text:
      valid = (val.type() == SqlValueType::Text);
      break;
    case StrictColumnType::Blob:
      valid = (val.type() == SqlValueType::Blob);
      break;
    case StrictColumnType::Any:
      valid = true;
      break;
  }
  if (valid) {
    return std::nullopt;
  }
  failure_action_ = VmFailureAction::Abort;
  const SqlValue& msg_val = program_->constant(operation.message);
  std::string message{"cannot store value in STRICT column"};
  if (const auto text = msg_val.text_value(); text.has_value()) {
    message.assign(text->bytes());
  }
  return std::unexpected(VmError(ErrorCode::Constraint, std::move(message)));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CopyInstruction& operation) {
  return CopyRegister(operation.output, Register(operation.input));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const EncodeRecordInstruction& operation) {
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  auto size = EncodedRecordSize(values, record_options_);
  if (!size.has_value()) {
    return std::unexpected(std::move(size.error()));
  }
  if (size->value() > limits_.maximum_value_bytes) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "encoded record exceeds value limit"));
  }
  SqlValue& output = registers_[operation.output.value()];
  auto destination = SqlValueAccess::PrepareBytes(output, *size);
  if (!destination.has_value()) {
    return std::unexpected(std::move(destination.error()));
  }
  auto encoded = EncodeRecordInto(values, *destination, record_options_);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  SqlValueAccess::CommitBytes(output, *encoded, SqlValueType::Blob);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const UnaryInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  switch (operation.operation) {
    case UnaryOperation::Negate: {
      std::optional<SqlValue> converted;
      const SqlValue& numeric = SqlValueAccess::NumericOperand(
          input, converted, SqlValueAccess::NumericOperandPolicy::Arithmetic);
      if (numeric.type() == SqlValueType::Null) {
        return SetNullRegister(operation.output);
      }
      if (const auto integer = numeric.integer_value(); integer.has_value()) {
        if (*integer == std::numeric_limits<std::int64_t>::min()) {
          return SetRegister(operation.output, -static_cast<double>(*integer));
        }
        return SetRegister(operation.output, -*integer);
      }
      return SetRegister(operation.output, -SqlValueAccess::Real(numeric));
    }
    case UnaryOperation::BitwiseNot:
      if (input.type() == SqlValueType::Null) {
        return SetNullRegister(operation.output);
      }
      return SetRegister(operation.output, BitwiseNot(NumericAsInteger(input)));
    case UnaryOperation::LogicalNot: {
      const SqlTruthValue truth = TruthValue(input);
      if (truth == SqlTruthValue::Null) {
        return SetNullRegister(operation.output);
      }
      return SetRegister(operation.output,
                         static_cast<std::int64_t>(truth == SqlTruthValue::False));
    }
  }
  assert(false && "BytecodeProgram::Build validates UnaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::ExecuteArithmetic(const BinaryInstruction& operation) {
  const SqlValue& original_left = Register(operation.left);
  const SqlValue& original_right = Register(operation.right);
  if (original_left.type() == SqlValueType::Null || original_right.type() == SqlValueType::Null) {
    return SetNullRegister(operation.output);
  }
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;
  const SqlValue& left = SqlValueAccess::NumericOperand(
      original_left, converted_left, SqlValueAccess::NumericOperandPolicy::Arithmetic);
  const SqlValue& right = SqlValueAccess::NumericOperand(
      original_right, converted_right, SqlValueAccess::NumericOperandPolicy::Arithmetic);

  const auto left_integer = left.integer_value();
  const auto right_integer = right.integer_value();
  if (operation.operation == BinaryOperation::Remainder) {
    const std::int64_t divisor = NumericAsInteger(right);
    if (divisor == 0) {
      return SetNullRegister(operation.output);
    }
    const std::int64_t dividend = NumericAsInteger(left);
    const std::int64_t remainder =
        dividend == std::numeric_limits<std::int64_t>::min() && divisor == -1 ? 0
                                                                              : dividend % divisor;
    if (left.type() == SqlValueType::Real || right.type() == SqlValueType::Real) {
      return SetRegister(operation.output, static_cast<double>(remainder));
    }
    return SetRegister(operation.output, remainder);
  }

  if (left_integer.has_value() && right_integer.has_value()) {
    switch (operation.operation) {
      case BinaryOperation::Add:
        if (const auto checked = CheckedAdd(*left_integer, *right_integer); checked.has_value()) {
          return SetRegister(operation.output, *checked);
        }
        break;
      case BinaryOperation::Multiply:
        if (const auto checked = CheckedMultiply(*left_integer, *right_integer);
            checked.has_value()) {
          return SetRegister(operation.output, *checked);
        }
        break;
      case BinaryOperation::Divide:
        if (*right_integer == 0) {
          return SetNullRegister(operation.output);
        }
        if (*left_integer != std::numeric_limits<std::int64_t>::min() || *right_integer != -1) {
          return SetRegister(operation.output, *left_integer / *right_integer);
        }
        break;
      case BinaryOperation::Subtract:
      case BinaryOperation::Remainder:
      case BinaryOperation::Concatenate:
      case BinaryOperation::BitwiseAnd:
      case BinaryOperation::BitwiseOr:
      case BinaryOperation::ShiftLeft:
      case BinaryOperation::ShiftRight:
      case BinaryOperation::LogicalAnd:
      case BinaryOperation::LogicalOr:
        assert(false && "ExecuteArithmetic called for non-arithmetic operation");
        std::unreachable();
    }
  }

  const double left_real = NumericAsDouble(left);
  const double right_real = NumericAsDouble(right);
  switch (operation.operation) {
    case BinaryOperation::Add:
      return SetRegister(operation.output, left_real + right_real);
    case BinaryOperation::Multiply:
      return SetRegister(operation.output, left_real * right_real);
    case BinaryOperation::Divide:
      if (right_real == 0.0) {
        return SetNullRegister(operation.output);
      }
      return SetRegister(operation.output, left_real / right_real);
    case BinaryOperation::Subtract:
    case BinaryOperation::Remainder:
    case BinaryOperation::Concatenate:
    case BinaryOperation::BitwiseAnd:
    case BinaryOperation::BitwiseOr:
    case BinaryOperation::ShiftLeft:
    case BinaryOperation::ShiftRight:
    case BinaryOperation::LogicalAnd:
    case BinaryOperation::LogicalOr:
      assert(false && "ExecuteArithmetic called for non-arithmetic operation");
      std::unreachable();
  }
  assert(false && "BytecodeProgram::Build validates BinaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::ExecuteConcatenate(const BinaryInstruction& operation) {
  const SqlValue& left = Register(operation.left);
  const SqlValue& right = Register(operation.right);
  SqlValue output;
  if (left.type() == SqlValueType::Null || right.type() == SqlValueType::Null) {
    return SetNullRegister(operation.output);
  }
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;
  const std::string_view left_bytes = ConcatenationBytes(left, converted_left);
  const std::string_view right_bytes = ConcatenationBytes(right, converted_right);
  if (left_bytes.size() > limits_.maximum_value_bytes ||
      right_bytes.size() > limits_.maximum_value_bytes - left_bytes.size()) {
    return std::unexpected(
        VmError(ErrorCode::TooLarge, "concatenated value exceeds the VM value limit"));
  }
  std::string bytes;
  bytes.reserve(left_bytes.size() + right_bytes.size());
  bytes.append(left_bytes);
  bytes.append(right_bytes);
  output = SqlValue::Text(std::move(bytes));
  return SetRegister(operation.output, std::move(output));
}
DispatchResult Vm::Impl::ExecuteBitwise(const BinaryInstruction& operation) {
  const SqlValue& left = Register(operation.left);
  const SqlValue& right = Register(operation.right);
  if (left.type() == SqlValueType::Null || right.type() == SqlValueType::Null) {
    return SetNullRegister(operation.output);
  }
  const std::int64_t left_integer = NumericAsInteger(left);
  const std::int64_t right_integer = NumericAsInteger(right);
  switch (operation.operation) {
    case BinaryOperation::BitwiseAnd:
      return SetRegister(operation.output, BitwiseAnd(left_integer, right_integer));
    case BinaryOperation::BitwiseOr:
      return SetRegister(operation.output, BitwiseOr(left_integer, right_integer));
    case BinaryOperation::ShiftLeft:
      return SetRegister(
          operation.output,
          ShiftInteger(ShiftArguments{.value = left_integer, .count = right_integer}, true));
    case BinaryOperation::ShiftRight:
      return SetRegister(
          operation.output,
          ShiftInteger(ShiftArguments{.value = left_integer, .count = right_integer}, false));
    case BinaryOperation::Add:
    case BinaryOperation::Subtract:
    case BinaryOperation::Multiply:
    case BinaryOperation::Divide:
    case BinaryOperation::Remainder:
    case BinaryOperation::Concatenate:
    case BinaryOperation::LogicalAnd:
    case BinaryOperation::LogicalOr:
      assert(false && "ExecuteBitwise called for non-bitwise operation");
      std::unreachable();
  }
  assert(false && "BytecodeProgram::Build validates BinaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::ExecuteLogical(const BinaryInstruction& operation) {
  return SetRegister(
      operation.output,
      LogicalBinary(TruthValue(Register(operation.left)), TruthValue(Register(operation.right)),
                    operation.operation == BinaryOperation::LogicalAnd));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const BinaryInstruction& operation) {
  switch (operation.operation) {
    case BinaryOperation::Subtract:
      SqlValueAccess::Subtract(registers_[operation.output.value()], Register(operation.left),
                               Register(operation.right));
      return std::nullopt;
    case BinaryOperation::Add:
    case BinaryOperation::Multiply:
    case BinaryOperation::Divide:
    case BinaryOperation::Remainder:
      return ExecuteArithmetic(operation);
    case BinaryOperation::Concatenate:
      return ExecuteConcatenate(operation);
    case BinaryOperation::BitwiseAnd:
    case BinaryOperation::BitwiseOr:
    case BinaryOperation::ShiftLeft:
    case BinaryOperation::ShiftRight:
      return ExecuteBitwise(operation);
    case BinaryOperation::LogicalAnd:
    case BinaryOperation::LogicalOr:
      return ExecuteLogical(operation);
  }
  assert(false && "BytecodeProgram::Build validates BinaryOperation");
  std::unreachable();
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ApplyAffinityInstruction& operation) {
  SqlValue output =
      modern_sqlite::ApplyAffinity(Register(operation.input).Clone(), operation.affinity);
  return SetRegister(operation.output, std::move(output));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const MustBeIntegerInstruction& operation) {
  const std::optional<std::int64_t> integer = LosslessRowId(Register(operation.input));
  if (!integer.has_value()) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "datatype mismatch"));
  }
  return SetRegister(operation.output, *integer);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RealAffinityInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  if (input.type() == SqlValueType::Integer) {
    return SetRegister(operation.output, static_cast<double>(SqlValueAccess::Integer(input)));
  }
  return CopyRegister(operation.output, input);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RealStorageAffinityInstruction& operation) {
  return SetRegister(operation.output, ApplyRealStorageAffinity(Register(operation.input).Clone()));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CastInstruction& operation) {
  SqlValue output = CastValue(Register(operation.input).Clone(), operation.target);
  return SetRegister(operation.output, std::move(output));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CompareInstruction& operation) {
  const SqlValue& original_left = Register(operation.left);
  const SqlValue& original_right = Register(operation.right);
  const SqlValue* left = &original_left;
  const SqlValue* right = &original_right;
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;

  if (original_left.type() != SqlValueType::Null && original_right.type() != SqlValueType::Null &&
      !(original_left.type() == SqlValueType::Integer &&
        original_right.type() == SqlValueType::Integer)) {
    if (operation.affinity == TypeAffinity::Numeric ||
        operation.affinity == TypeAffinity::Integer || operation.affinity == TypeAffinity::Real) {
      if (original_left.type() == SqlValueType::Text) {
        converted_left.emplace(
            modern_sqlite::ApplyAffinity(original_left.Clone(), TypeAffinity::Numeric));
        left = &*converted_left;
      }
      if (original_right.type() == SqlValueType::Text) {
        converted_right.emplace(
            modern_sqlite::ApplyAffinity(original_right.Clone(), TypeAffinity::Numeric));
        right = &*converted_right;
      }
    } else if (operation.affinity == TypeAffinity::Text &&
               (original_left.type() == SqlValueType::Text ||
                original_right.type() == SqlValueType::Text)) {
      if (original_left.type() == SqlValueType::Integer ||
          original_left.type() == SqlValueType::Real) {
        converted_left.emplace(
            modern_sqlite::ApplyAffinity(original_left.Clone(), TypeAffinity::Text));
        left = &*converted_left;
      }
      if (original_right.type() == SqlValueType::Integer ||
          original_right.type() == SqlValueType::Real) {
        converted_right.emplace(
            modern_sqlite::ApplyAffinity(original_right.Clone(), TypeAffinity::Text));
        right = &*converted_right;
      }
    }
  }

  const SqlTruthValue comparison =
      EvaluateSqlComparison(*left, *right, operation.comparison, CollationFor(operation.collation));
  return SetRegister(operation.output, comparison);
}
Result<const ResolvedCall*> Vm::Impl::ResolvedScalarCall(std::uint32_t address) const {
  if (address < resolved_call_slots_.size()) {
    const std::uint32_t slot = resolved_call_slots_[address];
    if (slot != vm_detail::kNoResolvedCallSlot) {
      return &resolved_calls_[slot];
    }
  }
  return std::unexpected(VmError(ErrorCode::Internal, "resolved scalar function call is missing"));
}
DispatchResult Vm::Impl::InvokeScalar(const ResolvedCall& call, std::span<const SqlValue> arguments,
                                      RegisterId output) {
  const ScalarFunctionContext context(*call.collation, ByteCount{limits_.maximum_value_bytes});
  auto value = call.function->Invoke(context, arguments);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  return SetRegister(output, std::move(*value));
}
DispatchResult Vm::Impl::Execute(std::uint32_t address, const CallScalarInstruction& operation) {
  auto call = ResolvedScalarCall(address);
  if (!call.has_value()) {
    return std::unexpected(std::move(call.error()));
  }
  const std::span<const SqlValue> arguments =
      operation.argument_count == 0U
          ? std::span<const SqlValue>{}
          : std::span<const SqlValue>{registers_}.subspan(operation.first_argument.value(),
                                                          operation.argument_count);
  return InvokeScalar(**call, arguments, operation.output);
}
DispatchResult Vm::Impl::Execute(std::uint32_t address,
                                 const CallColumnScalarInstruction& operation) {
  auto call = ResolvedScalarCall(address);
  if (!call.has_value()) {
    return std::unexpected(std::move(call.error()));
  }
  ColumnFunctionConsumer consumer{
      .function = *(*call)->function,
      .output = operation.output,
      .real_affinity = operation.real_affinity,
  };
  auto read = Execute(
      address,
      ReadFieldInstruction{
          .cursor = operation.cursor, .field = operation.field, .output = operation.argument},
      &consumer);
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  if (consumer.completed) {
    return std::nullopt;
  }
  if (operation.real_affinity) {
    auto applied = Execute(address, RealAffinityInstruction{.input = operation.argument,
                                                            .output = operation.argument});
    if (!applied.has_value()) {
      return std::unexpected(std::move(applied.error()));
    }
  }
  return InvokeScalar(**call,
                      std::span<const SqlValue>{registers_}.subspan(operation.argument.value(), 1),
                      operation.output);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const JumpInstruction& operation) {
  program_counter_ = operation.target.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const JumpIfInstruction& operation) {
  const SqlValue& input = Register(operation.input);
  bool should_jump = false;
  switch (operation.condition) {
    case JumpCondition::IfTrue:
      should_jump = TruthValue(input) == SqlTruthValue::True;
      break;
    case JumpCondition::IfFalse:
      should_jump = TruthValue(input) == SqlTruthValue::False;
      break;
    case JumpCondition::IfTrueOrNull:
      should_jump = TruthValue(input) != SqlTruthValue::False;
      break;
    case JumpCondition::IfFalseOrNull:
      should_jump = TruthValue(input) != SqlTruthValue::True;
      break;
    case JumpCondition::IfNull:
      should_jump = input.type() == SqlValueType::Null;
      break;
    case JumpCondition::IfNotNull:
      should_jump = input.type() != SqlValueType::Null;
      break;
  }
  if (should_jump) {
    program_counter_ = operation.target.value();
  }
  return std::nullopt;
}

VmExecutionContext::VmExecutionContext(BtreeDatabase& database,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : database_(&database),
      pager_(&database.pager()),
      catalog_generation_(catalog_generation),
      interrupt_flag_(interrupt_flag) {}

VmExecutionContext::VmExecutionContext(BtreeDatabase& database,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const TemporaryStorageFactory& temporary_storage,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : VmExecutionContext(database, catalog_generation, interrupt_flag) {
  temporary_storage_ = &temporary_storage;
}

VmExecutionContext::VmExecutionContext(TransactionWriter& writer,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : catalog_generation_(catalog_generation), interrupt_flag_(interrupt_flag) {
  if (BtreeDatabase* const db = writer.TryDatabase(); db != nullptr) {
    database_ = db;
    pager_ = &db->pager();
    writer_ = &writer;
  }
}

VmExecutionContext::VmExecutionContext(TransactionWriter& writer,
                                       std::optional<std::uint64_t> catalog_generation,
                                       const TemporaryStorageFactory& temporary_storage,
                                       const std::atomic<bool>* interrupt_flag) noexcept
    : VmExecutionContext(writer, catalog_generation, interrupt_flag) {
  temporary_storage_ = &temporary_storage;
}

VmEnvironment VmEnvironment::Core() noexcept {
  static const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  return {CoreFunctionRegistry(), collations, nullptr};
}

Vm::RecycledStorage::RecycledStorage() noexcept = default;

Vm::RecycledStorage::RecycledStorage(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

Vm::RecycledStorage::RecycledStorage(RecycledStorage&&) noexcept = default;

Vm::RecycledStorage& Vm::RecycledStorage::operator=(RecycledStorage&&) noexcept = default;

Vm::RecycledStorage::~RecycledStorage() = default;

void Vm::RecycledStorage::Reset() noexcept { impl_.reset(); }

Result<Vm> Vm::Create(const BytecodeProgram& program, VmEnvironment environment, VmLimits limits) {
  try {
    auto impl = std::make_unique<Impl>(program, environment, limits);
    Status initialized = impl->Initialize();
    if (!initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    return Vm(std::move(impl));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<Vm> Vm::CreateReusing(RecycledStorage& storage, const BytecodeProgram& program,
                             VmEnvironment environment, VmLimits limits) {
  if (storage.impl_ == nullptr) {
    return Create(program, environment, limits);
  }
  try {
    std::unique_ptr<Impl> impl = std::move(storage.impl_);
    Status rebound = impl->Rebind(program, environment, limits);
    if (!rebound.has_value()) {
      return std::unexpected(std::move(rebound.error()));
    }
    return Vm(std::move(impl));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Vm::RecycledStorage Vm::ReleaseStorageForReuse() && noexcept {
  if (impl_ != nullptr) {
    impl_->DetachForPool();
  }
  return RecycledStorage{std::move(impl_)};
}

Vm::Vm(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Vm::Vm(Vm&&) noexcept = default;

Vm& Vm::operator=(Vm&&) noexcept = default;

Vm::~Vm() = default;

Result<VmStep> Vm::Step() {
  const bool owns_execution =
      impl_ != nullptr && (impl_->state_ == VmState::Ready || impl_->state_ == VmState::Row);
  try {
    if (impl_ == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "cannot step a moved-from VM"));
    }
    return impl_->Step();
  } catch (const std::bad_alloc&) {
    if (owns_execution && impl_ != nullptr) {
      impl_->FailForException();
    }
    return std::unexpected(Error::OutOfMemory());
  } catch (...) {
    if (owns_execution && impl_ != nullptr) {
      impl_->FailForException();
    }
    throw;
  }
}

bool Vm::TryStepFast(VmStep& out, std::span<const SqlValue>* row_out) noexcept {
  if (impl_ == nullptr) {
    return false;
  }
  try {
    if (!impl_->StepFast(out)) {
      return false;
    }
    if (out == VmStep::Row && row_out != nullptr) {
      *row_out = impl_->row();
    }
    return true;
  } catch (const std::bad_alloc&) {
    impl_->FailForExceptionWithOom();
    return false;
  } catch (const std::length_error&) {
    impl_->FailForExceptionWithOom();
    return false;
  } catch (const std::exception& ex) {
    return impl_->FailFast(Error::Generic(ex.what()));
  } catch (...) {
    return impl_->FailFast(Error::Internal("unexpected exception during VM step"));
  }
}

bool Vm::has_pending_fast_error() const noexcept {
  return impl_ != nullptr && impl_->has_pending_fast_error();
}

Error Vm::TakePendingFastError() {
  if (impl_ == nullptr) {
    return VmError(ErrorCode::Misuse, "cannot read pending error from a moved-from VM");
  }
  return impl_->TakePendingFastError();
}

Status Vm::Reset() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "cannot reset a moved-from VM"));
    }
    return impl_->Reset();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Vm::Impl::FastHandledOutcome Vm::Impl::ExecStepNullRow(const NullRowInstruction& op,
                                                       FastStepLoc loc) {
  vm_detail::RuntimeCursor& rt = cursors_[op.cursor.value()];
  const bool can_park = !op.enabled && write_cursors_.empty() && pager_ != nullptr &&
                        pager_->cache_page_count() < pager_->cache_capacity_pages();
  if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
    rt.ClearRecordCache();
    if (can_park) {
      tbl->ParkPosition();
    } else if (auto cleared = tbl->ClearPosition(); !cleared.has_value()) {
      static_cast<void>(FailFastStep(loc.orig_pc, std::move(cleared.error()), loc.step_count));
      return FastHandledOutcome::Failed;
    }
    rt.row_state = op.enabled ? vm_detail::RuntimeCursor::RowState::VirtualNull
                              : vm_detail::RuntimeCursor::RowState::Ordinary;
    return FastHandledOutcome::Handled;
  }
  if (auto* idx = std::get_if<IndexBtreeCursor>(&rt.storage); idx != nullptr) {
    rt.ClearRecordCache();
    if (can_park) {
      idx->ParkPosition();
    } else if (auto cleared = idx->ClearPosition(); !cleared.has_value()) {
      static_cast<void>(FailFastStep(loc.orig_pc, std::move(cleared.error()), loc.step_count));
      return FastHandledOutcome::Failed;
    }
    rt.row_state = op.enabled ? vm_detail::RuntimeCursor::RowState::VirtualNull
                              : vm_detail::RuntimeCursor::RowState::Ordinary;
    return FastHandledOutcome::Handled;
  }
  return FastHandledOutcome::NeedFallback;
}

Vm::Impl::FastHandledOutcome Vm::Impl::ExecStepSeekRowIdSlow(const SeekRowIdInstruction& op,
                                                             std::int64_t key_int, FastStepLoc loc,
                                                             bool& found_out) {
  vm_detail::RuntimeCursor& rt = cursors_[op.cursor.value()];
  if (rt.peek_single_row_active) {
    if (auto mat = MaterializePeekSingleRowCursor(op.cursor, std::nullopt); !mat.has_value()) {
      static_cast<void>(FailFastStep(loc.orig_pc, std::move(mat.error()), loc.step_count));
      return FastHandledOutcome::Failed;
    }
  }
  const auto to_btree_mode = [](RowIdSeekMode m) noexcept -> BtreeSeekMode {
    switch (m) {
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
  };
  if (auto* tbl = std::get_if<TableBtreeCursor>(&rt.storage); tbl != nullptr) {
    rt.ClearRecordCache();
    auto found = tbl->SeekWithLocal(key_int, to_btree_mode(op.mode));
    if (!found.has_value()) {
      static_cast<void>(FailFastStep(loc.orig_pc, std::move(found.error()), loc.step_count));
      return FastHandledOutcome::Failed;
    }
    if (peek_single_row_active_count_ != 0U) {
      fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
    }
    found_out = found->found;
    if (found->found && found->has_local) {
      PrimeFastLocalRow(rt, found->local_payload, found->rowid);
      if (!write_cursors_.empty() && program_->cursor(op.cursor).database_index == 0U) {
        RecordTableLeafHint(
            PageNumber(program_->cursor(op.cursor).root_page.value()),
            TableLeafHint{.leaf_page = found->leaf_page, .cell_index = found->cell_index},
            found->rowid);
      }
    }
    return FastHandledOutcome::Handled;
  }
  if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
    rt.ClearRecordCache();
    auto found = mut->Seek(key_int, to_btree_mode(op.mode));
    if (!found.has_value()) {
      static_cast<void>(FailFastStep(loc.orig_pc, std::move(found.error()), loc.step_count));
      return FastHandledOutcome::Failed;
    }
    found_out = *found;
    if (*found) {
      ByteView local{};
      std::int64_t rid = 0;
      if (mut->TryBorrowLocalPayload(local, &rid)) {
        PrimeFastLocalRow(rt, local, rid);
      }
    }
    return FastHandledOutcome::Handled;
  }
  return FastHandledOutcome::NeedFallback;
}

bool Vm::Impl::ExecFastCopyFlatValue(const vm_detail::FastOp& op,
                                     std::uint64_t step_instruction_count, SqlValue& dst,
                                     const SqlValue& src) {
  if (src.type() == SqlValueType::Text) {
    const Utf8View tv = SqlValueAccess::Text(src);
    if (tv.bytes().size() > limits_.maximum_value_bytes) {
      return FailFastStep(op.orig_pc,
                          VmError(ErrorCode::TooLarge, "record field exceeds the VM value limit"),
                          step_instruction_count);
    }
    auto copied = SqlValueAccess::CopyText(dst, tv);
    if (!copied.has_value()) {
      return FailFastStep(op.orig_pc, std::move(copied.error()), step_instruction_count);
    }
    return true;
  }
  const ByteView bv = SqlValueAccess::Blob(src);
  if (bv.size() > limits_.maximum_value_bytes) {
    return FailFastStep(op.orig_pc,
                        VmError(ErrorCode::TooLarge, "record field exceeds the VM value limit"),
                        step_instruction_count);
  }
  auto copied = SqlValueAccess::CopyBlob(dst, bv);
  if (!copied.has_value()) {
    return FailFastStep(op.orig_pc, std::move(copied.error()), step_instruction_count);
  }
  return true;
}

}  // namespace modern_sqlite
