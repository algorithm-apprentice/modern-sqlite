#include <bit>

#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::DispatchResult;
using vm_detail::RuntimeCursor;
using vm_detail::RuntimeWriteCursor;
using vm_detail::ValueByteSize;
}  // namespace

void Vm::Impl::ClearRow() noexcept {
  row_first_ = 0;
  row_count_ = 0;
}
Result<StatementTemporaryStorage*> Vm::Impl::EnsureStatementTemporaryStorage() {
  if (temporary_storage_ == nullptr) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "temporary bytecode requires temporary storage"));
  }
  if (!statement_temporary_storage_.has_value()) {
    auto created = temporary_storage_->CreateStatementStorage();
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
    }
    statement_temporary_storage_.emplace(std::move(*created));
  }
  return &*statement_temporary_storage_;
}
void Vm::Impl::CloseCapabilities(std::optional<CoroutineId> scope) noexcept {
  const auto selected = [&](auto id) {
    if (!scope.has_value()) {
      return true;
    }
    const auto owner = program_->coroutine_owner(id);
    return owner.has_value() && program_->coroutine_contains(*scope, *owner);
  };
  for (std::size_t index = 0; index < cursors_.size(); ++index) {
    if (!selected(CursorId{static_cast<std::uint32_t>(index)})) {
      continue;
    }
    RuntimeCursor& cursor = cursors_[index];
    if (cursor.IsClosed() && cursor.row_state == RuntimeCursor::RowState::Ordinary &&
        !cursor.has_fast_local_row && !cursor.has_fast_rowid && cursor.fast_flat_row == nullptr &&
        !cursor.column_cache.bytes && !cursor.peek_single_row_active) {
      continue;
    }
    cursor.ClearRecordCache();
    DeactivatePeekSingleRowCursor(cursor);
    cursor.column_cache.bytes.reset();
    cursor.ReleaseStorageToReusePool();
  }
  if (!scope.has_value() && !write_cursors_.empty()) {
    for (RuntimeWriteCursor& cursor : write_cursors_) {
      cursor.fast_open = false;
      if (cursor.index_refill.has_value()) {
        cursor.index_refill.reset();
      }
      if (cursor.table.has_value()) {
        cursor.table.reset();
      }
      if (cursor.index.has_value()) {
        cursor.index.reset();
      }
    }
  }
  if (!sorters_.empty()) {
    for (std::size_t index = 0; index < sorters_.size(); ++index) {
      if (selected(SorterId{static_cast<std::uint32_t>(index)})) {
        sorter_caches_[index].Invalidate();
        sorters_[index].reset();
      }
    }
  }
  if (!top_ns_.empty()) {
    for (std::size_t index = 0; index < top_ns_.size(); ++index) {
      if (selected(TopNId{static_cast<std::uint32_t>(index)})) {
        top_ns_[index].reset();
      }
    }
  }
  if (!hash_groups_.empty()) {
    for (std::size_t index = 0; index < hash_groups_.size(); ++index) {
      if (selected(HashGroupId{static_cast<std::uint32_t>(index)})) {
        hash_groups_[index].reset();
      }
    }
  }
  if (!hash_joins_.empty()) {
    for (std::size_t index = 0; index < hash_joins_.size(); ++index) {
      if (selected(HashJoinId{static_cast<std::uint32_t>(index)})) {
        hash_joins_[index].reset();
      }
    }
  }
  if (!relations_.empty()) {
    for (std::size_t index = 0; index < relations_.size(); ++index) {
      const RelationId id{static_cast<std::uint32_t>(index)};
      if (selected(id)) {
        auto& runtime = relations_[index];
        if (scope.has_value() &&
            program_->relation(id).relation_purpose == RelationPurpose::ReusableMembership &&
            runtime.has_value() && runtime->state() == EphemeralRelationState::LookupReady) {
          continue;
        }
        runtime.reset();
        ClearRelationSubtypes(id);
      }
    }
  }
  if (!aggregates_.empty()) {
    for (std::size_t index = 0; index < aggregates_.size(); ++index) {
      if (selected(AggregateId{static_cast<std::uint32_t>(index)})) {
        aggregates_[index].state.reset();
      }
    }
  }
}
void Vm::Impl::ClearExecution() noexcept {
  deferred_sum_overflow_ = false;
  active_write_session_ = nullptr;
  if (!execution_dirty_) {
    return;
  }
  execution_dirty_ = false;
  if (!subroutine_continuations_.empty()) {
    subroutine_continuations_.clear();
  }
  if (!coroutines_.empty()) {
    std::ranges::fill(coroutines_, CoroutineContinuation{});
  }
  for (RuntimeCursor& cursor : cursors_) {
    if (!cursor.IsClosed() || cursor.row_state != RuntimeCursor::RowState::Ordinary ||
        cursor.has_fast_local_row || cursor.has_fast_rowid || cursor.fast_flat_row != nullptr ||
        cursor.column_cache.bytes || cursor.peek_single_row_active) {
      cursor.ClearRecordCache();
      DeactivatePeekSingleRowCursor(cursor);
      cursor.column_cache.bytes.reset();
      cursor.ReleaseStorageToReusePool();
    }
  }
  for (RuntimeWriteCursor& cursor : write_cursors_) {
    if (cursor.fast_open) {
      cursor.fast_open = false;
    }
    if (cursor.index_refill.has_value()) {
      cursor.index_refill.reset();
    }
    if (cursor.table.has_value()) {
      cursor.table.reset();
    }
    if (cursor.index.has_value()) {
      cursor.index.reset();
    }
  }
  if (has_any_aux_capabilities_) {
    bool need_close_aux = false;
    for (const auto& s : sorters_) {
      if (s.has_value()) {
        need_close_aux = true;
        break;
      }
    }
    if (!need_close_aux) {
      for (const auto& t : top_ns_) {
        if (t.has_value()) {
          need_close_aux = true;
          break;
        }
      }
    }
    if (!need_close_aux) {
      for (const auto& g : hash_groups_) {
        if (g.has_value()) {
          need_close_aux = true;
          break;
        }
      }
    }
    if (!need_close_aux) {
      for (const auto& j : hash_joins_) {
        if (j.has_value()) {
          need_close_aux = true;
          break;
        }
      }
    }
    if (!need_close_aux) {
      for (const auto& r : relations_) {
        if (r.has_value()) {
          need_close_aux = true;
          break;
        }
      }
    }
    if (!need_close_aux) {
      for (const auto& a : aggregates_) {
        if (a.state.has_value()) {
          need_close_aux = true;
          break;
        }
      }
    }
    if (need_close_aux) [[unlikely]] {
      CloseCapabilities(std::nullopt);
    }
  }
  if (statement_temporary_storage_.has_value()) {
    statement_temporary_storage_.reset();
  }
  // Bytecode dataflow verification guarantees every register read on the next execution is
  // written first, and hoisted BorrowStable constants stay valid until DetachForPool/Rebind.
  // Only registers holding external heap/pointer storage need release on Reset().
  for (SqlValue& value : registers_) {
    if (SqlValueAccess::HasExternalStorage(value)) [[unlikely]] {
      SqlValueAccess::ClearForReuse(value);
    }
  }
  ClearRow();
  execution_data_version_.reset();
  column_cache_counter_ = 1U;
  fast_row_epoch_ = 1U;
  column_write_counter_ = 0;
  rowid_list_index_ = 0;
  rowid_list_positioned_ = false;
  has_last_table_leaf_hint_ = false;
}

Status Vm::Impl::ValidateSchema(const Pager& pager,
                                std::optional<std::uint64_t> catalog_generation) {
  const SchemaVersionRequirement expected = program_->schema_version();
  if (!pager.in_read_transaction() && program_->requires_database_snapshot()) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "an active database snapshot is required"));
  }
  if (!catalog_generation.has_value() || *catalog_generation != expected.generation) {
    schema_expired_ = true;
    return std::unexpected(
        Error::Create(ErrorCode::SchemaChanged, "the bytecode catalog generation is stale"));
  }
  if (!pager.in_read_transaction()) {
    schema_expired_ = false;
    return {};
  }
  const DatabaseHeader* header = pager.header();
  const std::uint32_t schema_cookie = header == nullptr ? 0U : header->schema_cookie();
  if (schema_cookie != expected.schema_cookie) {
    schema_expired_ = true;
    return std::unexpected(
        Error::Create(ErrorCode::SchemaChanged, "the bytecode schema version is stale"));
  }
  schema_expired_ = false;

  const std::uint32_t raw_schema_format = header == nullptr ? 0U : header->schema_format();
  const std::uint32_t raw_encoding = header == nullptr ? 0U : header->text_encoding();
  if (raw_schema_format == 4U && raw_encoding == 1U) {
    record_options_.schema_format = DatabaseSchemaFormat::Four;
    return {};
  }
  auto schema_format = NormalizeSchemaFormat(raw_schema_format);
  if (!schema_format.has_value()) {
    return std::unexpected(std::move(schema_format.error()));
  }
  auto encoding = NormalizeTextEncoding(raw_encoding);
  if (!encoding.has_value()) {
    return std::unexpected(std::move(encoding.error()));
  }
  if (*encoding != DatabaseTextEncoding::Utf8) {
    return std::unexpected(
        Error::Create(ErrorCode::Protocol, "the VM currently supports only UTF-8 databases"));
  }
  record_options_.schema_format = *schema_format;
  return {};
}

bool Vm::Impl::TryAttachExecutionContextFast(VmExecutionContext context) noexcept {
  if (state_ != VmState::Ready || pager_ != nullptr || context.pager_ == nullptr ||
      !context.extra_databases_.empty() || program_->uses_extra_databases()) {
    return false;
  }
  if (context.temporary_storage_ != nullptr &&
      (context.pager_ != last_validated_pager_ ||
       context.temporary_storage_ != last_validated_temp_)) {
    if (!context.temporary_storage_->attached_to(*context.pager_)) {
      return false;
    }
    last_validated_pager_ = context.pager_;
    last_validated_temp_ = context.temporary_storage_;
  }
  if (program_->transaction_access() == ProgramTransactionAccess::Write &&
      context.writer_ == nullptr) {
    return false;
  }
  const SchemaVersionRequirement expected = program_->schema_version();
  if (!context.catalog_generation_.has_value() ||
      *context.catalog_generation_ != expected.generation) {
    return false;
  }
  if (!context.pager_->in_read_transaction()) {
    if (program_->requires_database_snapshot()) {
      return false;
    }
    schema_expired_ = false;
  } else {
    const DatabaseHeader* const header = context.pager_->TryHeaderFast();
    if (header == nullptr || header->schema_cookie() != expected.schema_cookie ||
        header->schema_format() != 4U || header->text_encoding() != 1U) {
      return false;
    }
    schema_expired_ = false;
    record_options_.schema_format = DatabaseSchemaFormat::Four;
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
  attached_data_version_ = program_->requires_database_snapshot()
                               ? std::optional<std::uint64_t>{pager_->data_version()}
                               : std::nullopt;
  return true;
}

bool Vm::Impl::CheckProgressCallback(std::uint64_t delta_ops) noexcept {
  if (progress_handler_ == nullptr || progress_handler_->callback == nullptr ||
      progress_handler_->interval == 0U) {
    return false;
  }
  const auto interval = static_cast<std::uint64_t>(progress_handler_->interval);
  progress_op_accum_ += delta_ops;
  while (progress_op_accum_ >= interval) {
    progress_op_accum_ -= interval;
    // Copy callback/user_data locally in case callback modifies or clears the handler.
    auto* const cb = progress_handler_->callback;
    void* const ud = progress_handler_->user_data;
    if (cb == nullptr) {
      return false;
    }
    if (cb(ud) != 0) {
      return true;
    }
    if (progress_handler_ == nullptr || progress_handler_->callback == nullptr ||
        progress_handler_->interval == 0U) {
      return false;
    }
  }
  return false;
}

bool Vm::Impl::TryDetachExecutionContextFast() noexcept {
  if (pager_ == nullptr || state_ == VmState::Row || state_ == VmState::Running) {
    return false;
  }
  if (execution_dirty_) {
    ClearExecution();
  }
  pager_ = nullptr;
  database_ = nullptr;
  catalog_generation_.reset();
  writer_ = nullptr;
  active_write_session_ = nullptr;
  temporary_storage_ = nullptr;
  interrupt_flag_ = nullptr;
  progress_handler_ = nullptr;
  update_hook_ = nullptr;
  progress_op_accum_ = 0U;
  attached_data_version_.reset();
  return true;
}

bool Vm::Impl::TryBindInt64Fast(ParameterId parameter, std::int64_t value) noexcept {
  if (state_ != VmState::Ready || parameter.value() >= parameters_.size() ||
      parameters_[parameter.value()].has_pointer()) {
    return false;
  }
  SqlValueAccess::SetInteger(parameters_[parameter.value()], value);
  return true;
}

bool Vm::Impl::TryBindTextFast(ParameterId parameter, std::string_view text) noexcept {
  if (state_ != VmState::Ready || parameter.value() >= parameters_.size() ||
      text.size() > limits_.maximum_value_bytes || parameters_[parameter.value()].has_pointer()) {
    return false;
  }
  SqlValue& dst = parameters_[parameter.value()];
  if (SqlValueAccess::TryCopySmallText(dst, text)) [[likely]] {
    return true;
  }
  return SqlValueAccess::CopyText(dst, Utf8View{text}).has_value();
}

bool Vm::Impl::TryResetFast() noexcept {
  if (pending_fast_error_.has_value()) {
    return false;
  }
  if (state_ == VmState::Ready) {
    return pager_ == nullptr && !execution_dirty_ && rowid_list_.empty();
  }
  if (state_ == VmState::Done) {
    if (pager_ != nullptr || execution_dirty_ || !rowid_list_.empty()) {
      return false;
    }
    program_counter_ = 0;
    executed_instruction_count_ = 0;
    change_count_ = 0;
    last_insert_rowid_event_.reset();
    failure_action_ = VmFailureAction::Abort;
    state_ = VmState::Ready;
    return true;
  }
  if (state_ == VmState::Row && program_ != nullptr && program_->read_only() &&
      extra_databases_.empty() && !has_any_aux_capabilities_ &&
      !statement_temporary_storage_.has_value()) {
    for (const SqlValue& value : registers_) {
      if (value.has_pointer()) [[unlikely]] {
        return false;
      }
    }
    ClearExecution();
    program_counter_ = 0;
    executed_instruction_count_ = 0;
    change_count_ = 0;
    last_insert_rowid_event_.reset();
    if (!rowid_list_.empty()) {
      rowid_list_.clear();
      rowid_list_index_ = 0;
      rowid_list_positioned_ = false;
    }
    state_ = VmState::Ready;
    failure_action_ = VmFailureAction::Abort;
    database_ = nullptr;
    pager_ = nullptr;
    catalog_generation_.reset();
    writer_ = nullptr;
    active_write_session_ = nullptr;
    temporary_storage_ = nullptr;
    interrupt_flag_ = nullptr;
    progress_handler_ = nullptr;
    update_hook_ = nullptr;
    progress_op_accum_ = 0U;
    attached_data_version_.reset();
    return true;
  }
  return false;
}

DispatchResult Vm::Impl::Execute(std::uint32_t, const OnceInstruction& operation) {
  std::uint32_t& epoch = once_epochs_[operation.site.value()];
  if (epoch == invocation_epoch_) {
    program_counter_ = operation.already_seen_target.value();
  } else {
    epoch = invocation_epoch_;
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CallSubroutineInstruction& operation) {
  subroutine_continuations_.push_back(SubroutineContinuation{
      .subroutine = operation.subroutine,
      .return_address = InstructionAddress{program_counter_},
  });
  program_counter_ = program_->subroutine(operation.subroutine).entry.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReturnSubroutineInstruction&) {
  program_counter_ = subroutine_continuations_.back().return_address.value();
  subroutine_continuations_.pop_back();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InitCoroutineInstruction& operation) {
  auto& coroutine = coroutines_[operation.coroutine.value()];
  if (coroutine.phase == CoroutinePhase::Running || coroutine.phase == CoroutinePhase::Suspended) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "cannot initialize a live coroutine"));
  }
  coroutine = CoroutineContinuation{
      .resume_address = program_->coroutine(operation.coroutine).entry,
      .phase = CoroutinePhase::Suspended,
  };
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResumeCoroutineInstruction& operation) {
  auto& coroutine = coroutines_[operation.coroutine.value()];
  if (coroutine.phase == CoroutinePhase::Ended) {
    program_counter_ = operation.exhausted_target.value();
    return std::nullopt;
  }
  if (coroutine.phase != CoroutinePhase::Suspended) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "coroutine is not resumable"));
  }
  coroutine.return_address = InstructionAddress{program_counter_};
  coroutine.exhausted_target = operation.exhausted_target;
  coroutine.phase = CoroutinePhase::Running;
  program_counter_ = coroutine.resume_address.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t address,
                                 const YieldCoroutineInstruction& operation) {
  auto& coroutine = coroutines_[operation.coroutine.value()];
  const auto& descriptor = program_->coroutine(operation.coroutine);
  if (coroutine.phase != CoroutinePhase::Running || address < descriptor.entry.value() ||
      address >= descriptor.end.value()) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "coroutine cannot yield here"));
  }
  const std::uint32_t returned = coroutine.return_address.value();
  assert(returned != 0U && returned <= program_->instructions().size());
  const auto* receiver =
      InstructionAs<ResumeCoroutineInstruction>(&program_->instructions()[returned - 1U]);
  if (receiver == nullptr) {
    assert(false && "BytecodeProgram::Build proves coroutine continuation is a matching resume");
    std::unreachable();
  }
  assert(receiver->coroutine == operation.coroutine);
  if (receiver->first_destination.has_value()) {
    MoveRegisters(descriptor.first_output, *receiver->first_destination, descriptor.output_count);
    for (std::size_t idx = 0U; idx < descriptor.output_count; ++idx) {
      registers_[receiver->first_destination->value() + idx].set_subtype(0U);
    }
  }
  coroutine.resume_address = InstructionAddress{program_counter_};
  coroutine.phase = CoroutinePhase::Suspended;
  program_counter_ = coroutine.return_address.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t address, const EndCoroutineInstruction& operation) {
  auto& coroutine = coroutines_[operation.coroutine.value()];
  const auto& descriptor = program_->coroutine(operation.coroutine);
  if (coroutine.phase != CoroutinePhase::Running || address < descriptor.entry.value() ||
      address >= descriptor.end.value()) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "coroutine cannot end here"));
  }
  coroutine.phase = CoroutinePhase::Ended;
  program_counter_ = coroutine.exhausted_target.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CancelCoroutineInstruction& operation) {
  for (std::size_t index = 0; index < coroutines_.size(); ++index) {
    if (program_->coroutine_contains(operation.coroutine,
                                     CoroutineId{static_cast<std::uint32_t>(index)}) &&
        coroutines_[index].phase == CoroutinePhase::Running) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "cannot cancel a running coroutine"));
    }
  }
  CloseCapabilities(operation.coroutine);
  for (std::size_t index = 0; index < coroutines_.size(); ++index) {
    if (program_->coroutine_contains(operation.coroutine,
                                     CoroutineId{static_cast<std::uint32_t>(index)})) {
      coroutines_[index] = CoroutineContinuation{.phase = CoroutinePhase::Cancelled};
    }
  }
  return std::nullopt;
}

Status Vm::Bind(ParameterId parameter, const SqlValue& value) {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "cannot bind a moved-from VM"));
    }
    return impl_->Bind(parameter, value);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::BindInt64(ParameterId parameter, std::int64_t value) {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "cannot bind a moved-from VM"));
    }
    return impl_->BindInt64(parameter, value);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::TransferBindingsFrom(Vm& source) {
  try {
    if (impl_ == nullptr || source.impl_ == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "binding transfer requires valid VMs"));
    }
    return impl_->TransferBindingsFrom(*source.impl_);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::ClearBindings() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "cannot clear bindings on a moved-from VM"));
    }
    return impl_->ClearBindings();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::AttachExecutionContext(VmExecutionContext context) {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "cannot attach execution context to a moved-from VM"));
    }
    return impl_->AttachExecutionContext(context);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::Impl::InitializeColdDescriptorCollations() {
  for (const WriteCursorDescriptor& descriptor : program_->write_cursors()) {
    if (descriptor.storage != WriteCursorStorageKind::Index) {
      continue;
    }
    for (const IndexColumnMetadata& column : descriptor.index_columns) {
      auto collation = ResolveCollationFast(column.collation);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
    }
  }
  const auto resolve_ordering_collations = [&](const auto& descriptors) -> Status {
    for (const auto& descriptor : descriptors) {
      for (const OrderingColumnMetadata& column : descriptor.key_columns) {
        auto collation = ResolveCollationFast(column.collation);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
      }
    }
    return {};
  };
  if (auto resolved = resolve_ordering_collations(program_->sorters()); !resolved.has_value()) {
    return resolved;
  }
  if (auto resolved = resolve_ordering_collations(program_->top_ns()); !resolved.has_value()) {
    return resolved;
  }
  if (auto resolved = resolve_ordering_collations(program_->relations()); !resolved.has_value()) {
    return resolved;
  }
  for (std::size_t index = 0; index < program_->record_comparisons().size(); ++index) {
    const auto& metadata = program_->record_comparisons()[index].key_columns;
    auto& columns = record_comparison_columns_[index];
    columns.reserve(metadata.size());
    for (const RecordComparisonColumnMetadata& key : metadata) {
      if (auto resolved = ResolveCollationFast(key.ordering.collation); !resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      columns.push_back(RecordValueComparisonKey{.field_index = key.field_index,
                                                 .ordering = RuntimeOrderingColumn(key.ordering)});
    }
  }
  return {};
}

Status Vm::Impl::InitializeColdAggregateAndWindowConfigs() {
  for (std::size_t index = 0; index < program_->hash_groups().size(); ++index) {
    const HashGroupDescriptor& desc = program_->hash_groups()[index];
    vm_detail::ResolvedHashGroupConfig& cfg = hash_group_configs_[index];
    cfg.key_columns.clear();
    cfg.key_columns.reserve(desc.key_columns.size());
    cfg.all_keys_builtin_collation = true;
    for (const OrderingColumnMetadata& col : desc.key_columns) {
      auto coll = ResolveCollation(col.collation);
      if (!coll.has_value()) {
        return std::unexpected(std::move(coll.error()));
      }
      vm_detail::HashGroupCollationKind kind = vm_detail::HashGroupCollationKind::Custom;
      if (*coll == &BinaryCollation()) {
        kind = vm_detail::HashGroupCollationKind::Binary;
      } else if (*coll == &NoCaseCollation()) {
        kind = vm_detail::HashGroupCollationKind::NoCase;
      } else if (*coll == &RTrimCollation()) {
        kind = vm_detail::HashGroupCollationKind::RTrim;
      } else {
        cfg.all_keys_builtin_collation = false;
      }
      cfg.key_columns.push_back(vm_detail::ResolvedHashGroupKeyColumn{
          .collation = *coll,
          .kind = kind,
          .order = col.order,
          .null_placement = col.null_placement,
      });
    }
    cfg.key_count = static_cast<std::uint32_t>(desc.key_columns.size());
    cfg.rep_count = desc.representative_count;
    cfg.step_value_count = desc.step_value_count;
    cfg.output_field_count = static_cast<std::uint32_t>(desc.output_field_count());
    cfg.single_binary_key =
        cfg.key_count == 1U && cfg.key_columns[0].kind == vm_detail::HashGroupCollationKind::Binary;
    cfg.all_aggregates_pure_builtin = true;
    cfg.any_defer_integer_overflow = false;
    cfg.aggregates.clear();
    cfg.aggregates.reserve(desc.aggregates.size());
    std::uint32_t offset = cfg.key_count + cfg.rep_count;
    for (std::size_t agg_i = 0; agg_i < desc.aggregates.size(); ++agg_i) {
      const AggregateDescriptor& adesc = desc.aggregates[agg_i];
      auto function =
          functions_->ResolveAggregate(program_->symbol(adesc.function), adesc.argument_count);
      if (!function.has_value()) {
        return std::unexpected(std::move(function.error()));
      }
      auto collation = ResolveCollation(adesc.collation);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      const bool has_filter = desc.aggregate_has_filter[agg_i] != 0U;
      const std::uint32_t filter_off = offset;
      if (has_filter) {
        ++offset;
      }
      const std::uint32_t arg_off = offset;
      offset += adesc.argument_count;
      if ((*function)->builtin_kind() == BuiltinAggregateKind::Other ||
          (*collation != &BinaryCollation() && *collation != &NoCaseCollation() &&
           *collation != &RTrimCollation())) {
        cfg.all_aggregates_pure_builtin = false;
      }
      if (adesc.defer_integer_overflow) {
        cfg.any_defer_integer_overflow = true;
      }
      cfg.aggregates.push_back(vm_detail::ResolvedHashGroupAggregate{
          .function = *function,
          .collation = *collation,
          .arg_count = adesc.argument_count,
          .arg_offset = arg_off,
          .filter_offset = filter_off,
          .has_filter = has_filter,
          .defer_integer_overflow = adesc.defer_integer_overflow,
      });
    }
  }
  for (std::size_t index = 0; index < program_->hash_joins().size(); ++index) {
    const HashJoinDescriptor& desc = program_->hash_joins()[index];
    vm_detail::ResolvedHashJoinConfig& cfg = hash_join_configs_[index];
    cfg.key_columns.clear();
    cfg.key_columns.reserve(desc.key_columns.size());
    cfg.all_keys_builtin_collation = true;
    cfg.any_reject_null = false;
    for (std::size_t col_i = 0; col_i < desc.key_columns.size(); ++col_i) {
      const OrderingColumnMetadata& col = desc.key_columns[col_i];
      auto coll = ResolveCollation(col.collation);
      if (!coll.has_value()) {
        return std::unexpected(std::move(coll.error()));
      }
      vm_detail::HashJoinCollationKind kind = vm_detail::HashJoinCollationKind::Custom;
      if (*coll == &BinaryCollation()) {
        kind = vm_detail::HashJoinCollationKind::Binary;
      } else if (*coll == &NoCaseCollation()) {
        kind = vm_detail::HashJoinCollationKind::NoCase;
      } else if (*coll == &RTrimCollation()) {
        kind = vm_detail::HashJoinCollationKind::RTrim;
      } else {
        cfg.all_keys_builtin_collation = false;
      }
      const bool reject_null = desc.key_reject_null[col_i] != 0U;
      if (reject_null) {
        cfg.any_reject_null = true;
      }
      cfg.key_columns.push_back(vm_detail::ResolvedHashJoinKeyColumn{
          .collation = *coll,
          .kind = kind,
          .order = col.order,
          .null_placement = col.null_placement,
          .reject_null = reject_null,
      });
    }
    cfg.key_count = static_cast<std::uint32_t>(desc.key_columns.size());
    cfg.total_field_count = static_cast<std::uint32_t>(desc.total_field_count());
    cfg.single_binary_key =
        cfg.key_count == 1U && cfg.key_columns[0].kind == vm_detail::HashJoinCollationKind::Binary;
    cfg.check_deferred_overflow = desc.check_deferred_overflow;
  }
  for (std::size_t index = 0; index < program_->windows().size(); ++index) {
    const WindowDescriptor& win_desc = program_->windows()[index];
    auto& runtime_win = windows_[index];
    runtime_win.invocations.resize(win_desc.invocations.size());
    for (std::size_t inv_idx = 0; inv_idx < win_desc.invocations.size(); ++inv_idx) {
      const WindowInvocationDescriptor& inv_desc = win_desc.invocations[inv_idx];
      auto& runtime_inv = runtime_win.invocations[inv_idx];
      if (inv_desc.kind == BytecodeWindowFunctionKind::Aggregate) {
        auto function = functions_->ResolveAggregate(
            program_->symbol(vm_detail::VerifiedOpen(inv_desc.aggregate_function)),
            inv_desc.argument_fields.size());
        if (!function.has_value()) {
          return std::unexpected(std::move(function.error()));
        }
        runtime_inv.aggregate_function = *function;
      }
      auto agg_coll = ResolveCollation(inv_desc.aggregate_collation);
      if (!agg_coll.has_value()) {
        return std::unexpected(std::move(agg_coll.error()));
      }
      runtime_inv.aggregate_collation = *agg_coll;
      runtime_inv.partition_collations.reserve(inv_desc.partition_by.size());
      for (const WindowColumnKeyDescriptor& key : inv_desc.partition_by) {
        auto coll = ResolveCollation(key.collation);
        if (!coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
        runtime_inv.partition_collations.push_back(*coll);
      }
      runtime_inv.order_collations.reserve(inv_desc.order_by.size());
      for (const WindowColumnKeyDescriptor& key : inv_desc.order_by) {
        auto coll = ResolveCollation(key.collation);
        if (!coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
        runtime_inv.order_collations.push_back(*coll);
      }
    }
  }
  return {};
}

Status Vm::Impl::InitializeSlowInstructionScan() {
  const std::span<const Instruction> instructions = program_->instructions();
  const bool peek_is_write =
      program_->transaction_access() == ProgramTransactionAccess::Write || !write_cursors_.empty();
  std::size_t peek_candidates = 0U;
  if (!cursors_.empty() && (!peek_is_write || (cursors_.size() == 1U && !write_cursors_.empty()))) {
    for (std::size_t i = 0U; i < cursors_.size(); ++i) {
      const ReadCursorDescriptor& desc = program_->cursor(CursorId{static_cast<std::uint32_t>(i)});
      if (desc.database_index == 0U && desc.storage == CursorStorageKind::RowIdTable) {
        cursors_[i].peek_single_row_eligible = true;
        ++peek_candidates;
      }
    }
  }
  const auto disqualify_peek = [&](CursorId cursor) noexcept {
    if (peek_candidates != 0U && cursor.value() < cursors_.size() &&
        cursors_[cursor.value()].peek_single_row_eligible) {
      cursors_[cursor.value()].peek_single_row_eligible = false;
      --peek_candidates;
    }
  };
  for (std::size_t index = 0; index < instructions.size(); ++index) {
    const Instruction& instruction = instructions[index];
    switch (InstructionKindOf(instruction)) {
      case InstructionKind::Compare: {
        auto collation =
            ResolveCollationFast(InstructionGet<CompareInstruction>(instruction).collation);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        break;
      }
      case InstructionKind::CallScalar:
      case InstructionKind::CallColumnScalar: {
        const bool is_call = InstructionKindOf(instruction) == InstructionKind::CallScalar;
        const SymbolId function_symbol =
            is_call ? InstructionGet<CallScalarInstruction>(instruction).function
                    : InstructionGet<CallColumnScalarInstruction>(instruction).function;
        const std::size_t argument_count =
            is_call ? InstructionGet<CallScalarInstruction>(instruction).argument_count : 1U;
        auto function = functions_->Resolve(program_->symbol(function_symbol), argument_count);
        if (!function.has_value()) {
          return std::unexpected(std::move(function.error()));
        }
        auto collation =
            is_call
                ? ResolveCollationFast(InstructionGet<CallScalarInstruction>(instruction).collation)
                : RegisteredCollation(BinaryCollation().name());
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        const bool is_builtin_collation = *collation == &BinaryCollation() ||
                                          *collation == &NoCaseCollation() ||
                                          *collation == &RTrimCollation();
        const bool is_pure_builtin = (*function)->is_library_builtin() &&
                                     (!(*function)->uses_collation() || is_builtin_collation);
        resolved_calls_.push_back(vm_detail::ResolvedCall{
            .address = static_cast<std::uint32_t>(index),
            .function = *function,
            .collation = *collation,
            .builtin_kind = (*function)->builtin_kind(),
            .is_pure_builtin = is_pure_builtin,
        });
        break;
      }
      case InstructionKind::SeekRowId: {
        const auto& op = InstructionGet<SeekRowIdInstruction>(instruction);
        if (op.mode != RowIdSeekMode::Equal) {
          disqualify_peek(op.cursor);
        }
        break;
      }
      case InstructionKind::SeekTableRowId: {
        const auto& op = InstructionGet<SeekTableRowIdInstruction>(instruction);
        if (peek_is_write || op.without_rowid_pk_count != 0U) {
          disqualify_peek(op.cursor);
        }
        break;
      }
      case InstructionKind::OpenMutation:
        disqualify_peek(InstructionGet<OpenMutationCursorInstruction>(instruction).cursor);
        break;
      case InstructionKind::Rewind:
        disqualify_peek(InstructionGet<RewindInstruction>(instruction).cursor);
        break;
      case InstructionKind::Next:
        disqualify_peek(InstructionGet<NextInstruction>(instruction).cursor);
        break;
      case InstructionKind::Last:
        disqualify_peek(InstructionGet<LastInstruction>(instruction).cursor);
        break;
      case InstructionKind::Previous:
        disqualify_peek(InstructionGet<PreviousInstruction>(instruction).cursor);
        break;
      case InstructionKind::SeekIndex:
        disqualify_peek(InstructionGet<SeekIndexInstruction>(instruction).cursor);
        break;
      case InstructionKind::CheckIndexRange:
        disqualify_peek(InstructionGet<CheckIndexRangeInstruction>(instruction).cursor);
        break;
      case InstructionKind::DeleteCurrentTable:
        disqualify_peek(InstructionGet<DeleteCurrentTableInstruction>(instruction).cursor);
        break;
      case InstructionKind::UpdateCurrentTable:
        disqualify_peek(InstructionGet<UpdateCurrentTableInstruction>(instruction).cursor);
        break;
      case InstructionKind::ComputeIndexStat1:
        disqualify_peek(InstructionGet<ComputeIndexStat1Instruction>(instruction).cursor);
        break;
      case InstructionKind::ComputeTableStat1:
        disqualify_peek(InstructionGet<ComputeTableStat1Instruction>(instruction).cursor);
        break;
      case InstructionKind::SeekRelationPrefix:
        disqualify_peek(InstructionGet<SeekRelationPrefixInstruction>(instruction).cursor);
        break;
      case InstructionKind::NextRelationPrefix:
        disqualify_peek(InstructionGet<NextRelationPrefixInstruction>(instruction).cursor);
        break;
      case InstructionKind::FilterVirtualCursor:
        disqualify_peek(InstructionGet<FilterVirtualCursorInstruction>(instruction).cursor);
        break;
      default:
        break;
    }
  }
  if (!resolved_calls_.empty()) {
    resolved_call_slots_.assign(instructions.size(), vm_detail::kNoResolvedCallSlot);
    for (std::uint32_t slot = 0U; slot < resolved_calls_.size(); ++slot) {
      resolved_call_slots_[resolved_calls_[slot].address] = slot;
    }
  }
  functions_ = nullptr;
  available_collations_ = {};
  return {};
}

Status Vm::Impl::Initialize() {
  if (functions_ == nullptr) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "VM environment is incomplete"));
  }
  if (const std::size_t max_sub = program_->verification_metrics().maximum_subroutine_depth;
      max_sub != 0U) [[unlikely]] {
    subroutine_continuations_.reserve(max_sub);
  }
  if (available_collations_.size() != 3U || available_collations_[0] != &BinaryCollation() ||
      available_collations_[1] != &NoCaseCollation() ||
      available_collations_[2] != &RTrimCollation()) [[unlikely]] {
    for (const Collation* collation : available_collations_) {
      if (collation == nullptr) [[unlikely]] {
        return std::unexpected(
            Error::Create(ErrorCode::Misuse, "VM environment contains a null collation"));
      }
    }
  }
  const ProgramExecutionSummary& summary = program_->execution_summary();
  if (summary.has_max_constant_bytes) [[likely]] {
    if (summary.max_constant_bytes > limits_.maximum_value_bytes) [[unlikely]] {
      return std::unexpected(
          Error::Create(ErrorCode::TooLarge, "bytecode constant exceeds the VM value limit"));
    }
  } else if (limits_.maximum_value_bytes < 8U) [[unlikely]] {
    for (const SqlValue& constant : program_->constants()) {
      if (ValueByteSize(constant) > limits_.maximum_value_bytes) {
        return std::unexpected(
            Error::Create(ErrorCode::TooLarge, "bytecode constant exceeds the VM value limit"));
      }
    }
  } else {
    for (const SqlValue& constant : program_->constants()) {
      const SqlValueType type = constant.type();
      if ((type == SqlValueType::Text || type == SqlValueType::Blob) &&
          ValueByteSize(constant) > limits_.maximum_value_bytes) [[unlikely]] {
        return std::unexpected(
            Error::Create(ErrorCode::TooLarge, "bytecode constant exceeds the VM value limit"));
      }
    }
  }

  for (const ReadCursorDescriptor& descriptor : program_->cursors()) {
    if (descriptor.storage != CursorStorageKind::Index) {
      continue;
    }
    for (const IndexColumnMetadata& column : descriptor.index_columns) {
      auto collation = ResolveCollationFast(column.collation);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
    }
  }
  if (has_cold_rebind_state_) [[unlikely]] {
    if (auto status = InitializeColdDescriptorCollations(); !status.has_value()) {
      return status;
    }
  }
  for (std::size_t index = 0; index < program_->aggregates().size(); ++index) {
    const AggregateDescriptor& descriptor = program_->aggregates()[index];
    auto function = functions_->ResolveAggregate(program_->symbol(descriptor.function),
                                                 descriptor.argument_count);
    if (!function.has_value()) {
      return std::unexpected(std::move(function.error()));
    }
    auto collation = ResolveCollationFast(descriptor.collation);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    aggregates_[index].function = *function;
    aggregates_[index].collation = *collation;
    aggregates_[index].defer_integer_overflow = descriptor.defer_integer_overflow;
  }
  if (has_cold_rebind_state_) [[unlikely]] {
    if (auto status = InitializeColdAggregateAndWindowConfigs(); !status.has_value()) {
      return status;
    }
  }

  if (summary.instruction_summary_valid && !summary.has_scalar_calls &&
      !summary.compare_collation_overflow) [[likely]] {
    std::uint64_t pm = summary.peek_single_row_cursor_mask;
    while (pm != 0U) {
      const auto idx = static_cast<std::size_t>(std::countr_zero(pm));
      cursors_[idx].peek_single_row_eligible = true;
      pm &= (pm - 1U);
    }
    std::uint64_t cm = summary.compare_collation_mask;
    while (cm != 0U) {
      const auto sym_idx = static_cast<std::uint32_t>(std::countr_zero(cm));
      auto collation = ResolveCollationFast(SymbolId{sym_idx});
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      cm &= (cm - 1U);
    }
    functions_ = nullptr;
    available_collations_ = {};
    return {};
  }
  return InitializeSlowInstructionScan();
}

Status Vm::DetachExecutionContext() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "cannot detach execution context from a moved-from VM"));
    }
    return impl_->DetachExecutionContext();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool Vm::TryBindInt64Fast(ParameterId parameter, std::int64_t value) noexcept {
  return impl_ != nullptr && impl_->TryBindInt64Fast(parameter, value);
}

bool Vm::TryBindTextFast(ParameterId parameter, std::string_view text) noexcept {
  return impl_ != nullptr && impl_->TryBindTextFast(parameter, text);
}

bool Vm::TryAttachExecutionContextFast(VmExecutionContext context) noexcept {
  return impl_ != nullptr && impl_->TryAttachExecutionContextFast(context);
}

bool Vm::TryDetachExecutionContextFast() noexcept {
  return impl_ != nullptr && impl_->TryDetachExecutionContextFast();
}

bool Vm::TryResetFast() noexcept { return impl_ != nullptr && impl_->TryResetFast(); }

VmState Vm::state() const noexcept { return impl_ == nullptr ? VmState::Invalid : impl_->state_; }

bool Vm::has_execution_context() const noexcept {
  return impl_ != nullptr && impl_->pager_ != nullptr;
}

bool Vm::schema_expired() const noexcept { return impl_ != nullptr && impl_->schema_expired_; }

std::span<const SqlValue> Vm::row() const noexcept {
  return impl_ == nullptr ? std::span<const SqlValue>{} : impl_->row();
}

std::span<const SqlValue> Vm::bindings() const noexcept {
  return impl_ == nullptr ? std::span<const SqlValue>{} : impl_->bindings();
}

std::uint64_t Vm::executed_instruction_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->executed_instruction_count_;
}

std::uint64_t Vm::change_count() const noexcept {
  return impl_ == nullptr ? 0U : impl_->change_count_;
}

std::optional<std::int64_t> Vm::last_insert_rowid_event() const noexcept {
  return impl_ == nullptr ? std::nullopt : impl_->last_insert_rowid_event_;
}

VmFailureAction Vm::failure_action() const noexcept {
  return impl_ == nullptr ? VmFailureAction::Abort : impl_->failure_action_;
}

}  // namespace modern_sqlite
