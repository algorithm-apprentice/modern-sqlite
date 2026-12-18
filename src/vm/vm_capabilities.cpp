#include <bit>

#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::ColumnFunctionConsumer;
using vm_detail::DispatchResult;
using vm_detail::kSharedColumnThresholdBytes;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeColumnCache;
using vm_detail::RuntimeCursor;
using vm_detail::RuntimeIndexRefill;
using vm_detail::RuntimeWriteCursor;
using vm_detail::ValueByteSize;
using vm_detail::VerifiedOpen;
using vm_detail::VmError;
}  // namespace

DispatchResult Vm::Impl::Execute(std::uint32_t, const ResultRowInstruction& operation) {
  column_cache_counter_ = (column_cache_counter_ + 2U) | 1U;
  row_first_ = operation.first.value();
  row_count_ = operation.count;
  state_ = VmState::Row;
  return VmStep::Row;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenSorterInstruction& operation) {
  std::optional<RecordSorter>& runtime = sorters_[operation.sorter.value()];
  assert(!runtime.has_value());

  auto storage = EnsureStatementTemporaryStorage();
  if (!storage.has_value()) {
    return std::unexpected(std::move(storage.error()));
  }
  auto created =
      (*storage)->CreateRecordSorter(RuntimeOrderingDescriptor(program_->sorter(operation.sorter)));
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  auto& sc = sorter_caches_[operation.sorter.value()];
  sc.Invalidate();
  const std::uint32_t field_count = program_->sorter(operation.sorter).field_count;
  if (sc.columns.prepared_field_count() != field_count) {
    auto prepared = sc.columns.Prepare(field_count);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
  }
  runtime.emplace(std::move(*created));
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertSorterInstruction& operation) {
  RecordSorter& runtime = VerifiedOpen(sorters_[operation.sorter.value()]);
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  auto inserted = runtime.Insert(values);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertEncodedSorterInstruction& operation) {
  RecordSorter& runtime = VerifiedOpen(sorters_[operation.sorter.value()]);
  const SqlValue& record = Register(operation.record);
  if (record.type() != SqlValueType::Blob) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "sorter record is not a BLOB"));
  }
  auto inserted = runtime.InsertEncoded(SqlValueAccess::Blob(record));
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindSorterInstruction& operation) {
  RecordSorter& runtime = VerifiedOpen(sorters_[operation.sorter.value()]);
  const auto target = program_->sorter(operation.sorter).index_refill_cursor;
  if (target.has_value()) {
    auto index_writer = RequireIndexWriter(*target);
    if (!index_writer.has_value()) {
      return std::unexpected(std::move(index_writer.error()));
    }
    RuntimeWriteCursor& index = WriteCursor(*target);
    if (index.index_refill.has_value()) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "index refill requires an unused index writer"));
    }
    auto cursor = (*index_writer)->OpenAppendCursor();
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    index.index_refill.emplace(RuntimeIndexRefill{.cursor = std::move(*cursor)});
  }
  auto rewound = runtime.Rewind();
  sorter_caches_[operation.sorter.value()].Invalidate();
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (runtime.state() == RecordSorterState::Exhausted) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadSorterFieldInstruction& operation) {
  const RecordSorter& runtime = VerifiedOpen(sorters_[operation.sorter.value()]);
  ByteView raw_bytes{};
  if (runtime.TryBorrowCurrentBytes(raw_bytes)) {
    const bool allow_const = record_options_.schema_format >= DatabaseSchemaFormat::Four;
    const FastRecordScalar col = TryReadInlineRecordField(raw_bytes, operation.field, allow_const);
    SqlValue& dst = registers_[operation.output.value()];
    switch (col.kind) {
      case FastRecordScalarKind::Integer:
        SqlValueAccess::SetInteger(dst, col.integer_value);
        return std::nullopt;
      case FastRecordScalarKind::Null:
        SqlValueAccess::SetNull(dst);
        return std::nullopt;
      case FastRecordScalarKind::Real:
        SqlValueAccess::SetReal(dst, col.real_value);
        return std::nullopt;
      case FastRecordScalarKind::Text:
        if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
          auto copied = SqlValueAccess::CopyText(dst, Utf8View{AsStringView(col.bytes_value)});
          if (!copied.has_value()) {
            return std::unexpected(std::move(copied.error()));
          }
          return std::nullopt;
        }
        break;
      case FastRecordScalarKind::Blob:
        if (col.bytes_value.size() <= limits_.maximum_value_bytes) {
          auto copied = SqlValueAccess::CopyBlob(dst, col.bytes_value);
          if (!copied.has_value()) {
            return std::unexpected(std::move(copied.error()));
          }
          return std::nullopt;
        }
        break;
      case FastRecordScalarKind::Missing:
      case FastRecordScalarKind::Fallback:
        break;
    }
  }
  auto record = runtime.current_record();
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  auto field = record->field(operation.field);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  return SetRecordField(operation.output, *field);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextSorterInstruction& operation) {
  RecordSorter& runtime = VerifiedOpen(sorters_[operation.sorter.value()]);
  sorter_caches_[operation.sorter.value()].Invalidate();
  auto advanced = runtime.Next();
  if (!advanced.has_value()) {
    return std::unexpected(std::move(advanced.error()));
  }
  if (*advanced) {
    program_counter_ = operation.next_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResetSorterInstruction& operation) {
  RecordSorter& runtime = VerifiedOpen(sorters_[operation.sorter.value()]);
  sorter_caches_[operation.sorter.value()].Invalidate();
  auto reset = runtime.Reset();
  if (!reset.has_value()) {
    return std::unexpected(std::move(reset.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseSorterInstruction& operation) {
  std::optional<RecordSorter>& slot = sorters_[operation.sorter.value()];
  sorter_caches_[operation.sorter.value()].Invalidate();
  VerifiedOpen(slot).Close();
  slot.reset();
  return std::nullopt;
}
Result<std::size_t> Vm::Impl::ReadTopNBound(RegisterId input) const {
  const auto bound = Register(input).integer_value();
  if (!bound.has_value() || *bound < 0) {
    return std::unexpected(
        VmError(ErrorCode::TypeMismatch, "top-N bound must be a nonnegative integer"));
  }
  const auto unsigned_bound = static_cast<std::uint64_t>(*bound);
  if (unsigned_bound > std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "top-N bound is too large"));
  }
  return static_cast<std::size_t>(unsigned_bound);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenTopNInstruction& operation) {
  if (temporary_storage_ == nullptr) {
    return std::unexpected(VmError(ErrorCode::Misuse, "top-N bytecode requires temporary storage"));
  }
  std::optional<BoundedTopN>& runtime = top_ns_[operation.top_n.value()];
  assert(!runtime.has_value());
  auto bound = ReadTopNBound(operation.bound);
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  auto storage = EnsureStatementTemporaryStorage();
  if (!storage.has_value()) {
    return std::unexpected(std::move(storage.error()));
  }
  RecordSorterDescriptor desc = RuntimeOrderingDescriptor(program_->top_n(operation.top_n));
  desc.prefer_in_memory_heap = (*bound > 0U && *bound <= 4096U);
  auto created = (*storage)->CreateTopN(desc, *bound);
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  runtime.emplace(std::move(*created));
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckTopNInstruction& operation) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  const auto key = std::span<const SqlValue>{registers_}.subspan(operation.first_key.value(),
                                                                 operation.key_count);
  auto checked = runtime.CheckCandidateValues(key);
  if (!checked.has_value()) {
    return std::unexpected(std::move(checked.error()));
  }
  if (*checked == TopNCheckResult::Rejected) {
    program_counter_ = operation.rejected_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertTopNInstruction& operation) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  std::array<std::byte, 256> stack_buffer{};
  auto encoded_size = EncodedRecordSize(values, record_options_);
  if (!encoded_size.has_value()) {
    return std::unexpected(std::move(encoded_size.error()));
  }
  if (encoded_size->value() <= stack_buffer.size()) {
    auto written = EncodeRecordInto(
        values, MutableByteView{stack_buffer}.first(encoded_size->value()), record_options_);
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
    auto inserted = runtime.InsertEncoded(ByteView{stack_buffer}.first(written->value()));
    if (!inserted.has_value()) {
      return std::unexpected(std::move(inserted.error()));
    }
    return std::nullopt;
  }
  auto encoded = EncodeRecord(values, record_options_);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  auto inserted = runtime.Insert(std::move(*encoded));
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertEncodedTopNInstruction& operation) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  const SqlValue& record = Register(operation.record);
  if (record.type() != SqlValueType::Blob) {
    return std::unexpected(VmError(ErrorCode::TypeMismatch, "top-N record is not a BLOB"));
  }
  auto inserted = runtime.InsertEncoded(SqlValueAccess::Blob(record));
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindTopNInstruction& operation) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  auto rewound = runtime.Rewind();
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (runtime.state() == BoundedTopNState::Exhausted) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadTopNFieldInstruction& operation) {
  const BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  auto record = runtime.current_record();
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  auto field = record->field(operation.field);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  return SetRecordField(operation.output, *field);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextTopNInstruction& operation) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  auto advanced = runtime.Next();
  if (!advanced.has_value()) {
    return std::unexpected(std::move(advanced.error()));
  }
  if (*advanced) {
    program_counter_ = operation.next_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResetTopNInstruction& operation) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  std::optional<std::size_t> residual_bound;
  if (operation.residual_bound.has_value()) {
    auto decoded = ReadTopNBound(*operation.residual_bound);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    residual_bound = *decoded;
  }
  auto reset = residual_bound.has_value() ? runtime.ResetBlock(*residual_bound) : runtime.Reset();
  if (!reset.has_value()) {
    return std::unexpected(std::move(reset.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseTopNInstruction& operation) {
  std::optional<BoundedTopN>& slot = top_ns_[operation.top_n.value()];
  VerifiedOpen(slot).Close();
  slot.reset();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenHashGroupInstruction& operation) {
  std::optional<vm_detail::RuntimeHashGroup>& slot = hash_groups_[operation.hash_group.value()];
  assert(!slot.has_value());
  std::size_t budget_bytes = 0U;
  bool file_spill = false;
  if (temporary_storage_ != nullptr) {
    budget_bytes = temporary_storage_->sorter_memory_threshold().value();
    file_spill = temporary_storage_->file_spill_enabled();
  }
  slot.emplace(hash_group_configs_[operation.hash_group.value()], record_options_,
               vm_detail::RuntimeHashGroupOptions{
                   .max_value_bytes = limits_.maximum_value_bytes,
                   .memory_budget_bytes = budget_bytes,
                   .file_spill_enabled = file_spill,
               });
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const StepHashGroupInstruction& operation) {
  vm_detail::RuntimeHashGroup& runtime = VerifiedOpen(hash_groups_[operation.hash_group.value()]);
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  Status stepped;
  if (!runtime.TryStepFastIntHit(values, stepped)) {
    stepped = runtime.Step(values, [this]() { return EnsureStatementTemporaryStorage(); });
  }
  if (!stepped.has_value()) {
    return std::unexpected(std::move(stepped.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindHashGroupInstruction& operation) {
  vm_detail::RuntimeHashGroup& runtime = VerifiedOpen(hash_groups_[operation.hash_group.value()]);
  auto rewound = runtime.Rewind();
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (hash_group_configs_[operation.hash_group.value()].any_defer_integer_overflow) {
    deferred_sum_overflow_ = *rewound && runtime.current_group_overflowed();
  }
  if (!*rewound) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadHashGroupFieldInstruction& operation) {
  const vm_detail::RuntimeHashGroup& runtime =
      VerifiedOpen(hash_groups_[operation.hash_group.value()]);
  const SqlValue& value = runtime.field(operation.field);
  if (ValueByteSize(value) > limits_.maximum_value_bytes) {
    return std::unexpected(
        VmError(ErrorCode::TooLarge, "hash-group field exceeds the VM value limit"));
  }
  auto copied = SqlValueAccess::Copy(registers_[operation.output.value()], value);
  if (!copied.has_value()) {
    return std::unexpected(std::move(copied.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextHashGroupInstruction& operation) {
  vm_detail::RuntimeHashGroup& runtime = VerifiedOpen(hash_groups_[operation.hash_group.value()]);
  auto advanced = runtime.Next();
  if (!advanced.has_value()) {
    return std::unexpected(std::move(advanced.error()));
  }
  if (hash_group_configs_[operation.hash_group.value()].any_defer_integer_overflow) {
    deferred_sum_overflow_ = *advanced && runtime.current_group_overflowed();
  }
  if (*advanced) {
    program_counter_ = operation.next_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseHashGroupInstruction& operation) {
  std::optional<vm_detail::RuntimeHashGroup>& slot = hash_groups_[operation.hash_group.value()];
  VerifiedOpen(slot).Close();
  slot.reset();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenHashJoinInstruction& operation) {
  std::optional<vm_detail::RuntimeHashJoin>& slot = hash_joins_[operation.hash_join.value()];
  assert(!slot.has_value());
  std::size_t budget_bytes = 0U;
  bool file_spill = false;
  if (temporary_storage_ != nullptr) {
    budget_bytes = temporary_storage_->sorter_memory_threshold().value();
    file_spill = temporary_storage_->file_spill_enabled();
  }
  if (hash_join_configs_[operation.hash_join.value()].check_deferred_overflow) {
    deferred_sum_overflow_ = false;
  }
  slot.emplace(hash_join_configs_[operation.hash_join.value()], record_options_,
               vm_detail::RuntimeHashJoinOptions{
                   .max_value_bytes = limits_.maximum_value_bytes,
                   .memory_budget_bytes = budget_bytes,
                   .file_spill_enabled = file_spill,
               });
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckHashJoinInstruction& operation) {
  const vm_detail::RuntimeHashJoin& runtime =
      VerifiedOpen(hash_joins_[operation.hash_join.value()]);
  if (runtime.is_sealed()) {
    program_counter_ =
        runtime.is_empty() ? operation.empty_target.value() : operation.ready_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const BuildHashJoinInstruction& operation) {
  vm_detail::RuntimeHashJoin& runtime = VerifiedOpen(hash_joins_[operation.hash_join.value()]);
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  const bool check_ov = hash_join_configs_[operation.hash_join.value()].check_deferred_overflow;
  const bool row_ov = check_ov && deferred_sum_overflow_;
  if (check_ov) {
    deferred_sum_overflow_ = false;
  }
  auto built =
      runtime.Build(values, [this]() { return EnsureStatementTemporaryStorage(); }, row_ov);
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SealHashJoinInstruction& operation) {
  vm_detail::RuntimeHashJoin& runtime = VerifiedOpen(hash_joins_[operation.hash_join.value()]);
  auto sealed = runtime.Seal([this]() { return EnsureStatementTemporaryStorage(); });
  if (!sealed.has_value()) {
    return std::unexpected(std::move(sealed.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ProbeHashJoinInstruction& operation) {
  vm_detail::RuntimeHashJoin& runtime = VerifiedOpen(hash_joins_[operation.hash_join.value()]);
  const auto keys = std::span<const SqlValue>{registers_}.subspan(operation.first_key.value(),
                                                                  operation.key_count);
  bool found = false;
  if (operation.key_count == 1U && runtime.TryProbeFastInt(keys[0], found)) {
    if (!found) {
      program_counter_ = operation.missing_target.value();
    } else if (runtime.current_row_overflowed()) [[unlikely]] {
      return std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
    }
    return std::nullopt;
  }
  auto probed = runtime.Probe(keys);
  if (!probed.has_value()) {
    return std::unexpected(std::move(probed.error()));
  }
  if (!*probed) {
    program_counter_ = operation.missing_target.value();
  } else if (runtime.current_row_overflowed()) [[unlikely]] {
    return std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextHashJoinInstruction& operation) {
  vm_detail::RuntimeHashJoin& runtime = VerifiedOpen(hash_joins_[operation.hash_join.value()]);
  bool found = false;
  if (runtime.TryNextFastInt(found)) {
    if (found) {
      program_counter_ = operation.next_target.value();
    }
    return std::nullopt;
  }
  auto advanced = runtime.Next();
  if (!advanced.has_value()) {
    return std::unexpected(std::move(advanced.error()));
  }
  if (*advanced) {
    program_counter_ = operation.next_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadHashJoinFieldInstruction& operation) {
  const vm_detail::RuntimeHashJoin& runtime =
      VerifiedOpen(hash_joins_[operation.hash_join.value()]);
  const SqlValue* value = runtime.TryCurrentFieldFast(operation.field);
  if (value == nullptr) {
    SqlValueAccess::SetNull(registers_[operation.output.value()]);
    return std::nullopt;
  }
  if (ValueByteSize(*value) > limits_.maximum_value_bytes) {
    return std::unexpected(
        VmError(ErrorCode::TooLarge, "hash-join field exceeds the VM value limit"));
  }
  auto copied = SqlValueAccess::Copy(registers_[operation.output.value()], *value);
  if (!copied.has_value()) {
    return std::unexpected(std::move(copied.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NullHashJoinInstruction& operation) {
  vm_detail::RuntimeHashJoin& runtime = VerifiedOpen(hash_joins_[operation.hash_join.value()]);
  runtime.SetNullRow(operation.enabled);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseHashJoinInstruction& operation) {
  std::optional<vm_detail::RuntimeHashJoin>& slot = hash_joins_[operation.hash_join.value()];
  VerifiedOpen(slot).Close();
  slot.reset();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenRelationInstruction& operation) {
  std::optional<EphemeralRelation>& runtime = relations_[operation.relation.value()];
  assert(!runtime.has_value());
  auto storage = EnsureStatementTemporaryStorage();
  if (!storage.has_value()) {
    return std::unexpected(std::move(storage.error()));
  }
  auto created = (*storage)->CreateEphemeralRelation(
      RuntimeRelationDescriptor(program_->relation(operation.relation)));
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  runtime.emplace(std::move(*created));
  ClearRelationSubtypes(operation.relation);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertRelationInstruction& operation) {
  EphemeralRelation& runtime = Relation(operation.relation);
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  InvalidateRelationBorrower(operation.relation);
  const auto purpose = program_->relation(operation.relation).relation_purpose;
  if (purpose == RelationPurpose::Materialized) {
    auto appended = runtime.AppendRow(values);
    if (!appended.has_value()) {
      return std::unexpected(std::move(appended.error()));
    }
    if (auto sub_st = RecordRelationRowSubtypes(operation.relation, values); !sub_st.has_value()) {
      return std::unexpected(std::move(sub_st.error()));
    }
    return std::nullopt;
  }
  if (purpose == RelationPurpose::Queue) {
    auto enqueued = runtime.EnqueueRow(values);
    if (!enqueued.has_value()) {
      return std::unexpected(std::move(enqueued.error()));
    }
    return std::nullopt;
  }
  const EphemeralInsertMode mode = operation.mode == RelationInsertMode::ReplaceExisting
                                       ? EphemeralInsertMode::ReplaceExisting
                                       : EphemeralInsertMode::KeepExisting;
  auto inserted = runtime.InsertValues(values, mode);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  if (*inserted != EphemeralInsertResult::Inserted) {
    program_counter_ = operation.duplicate_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ContainsRelationInstruction& operation) {
  EphemeralRelation& runtime = Relation(operation.relation);
  const auto key = std::span<const SqlValue>{registers_}.subspan(operation.first_key.value(),
                                                                 operation.key_count);
  auto contained = runtime.ContainsValues(key);
  if (!contained.has_value()) {
    return std::unexpected(std::move(contained.error()));
  }
  if (*contained) {
    program_counter_ = operation.found_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const DeleteRelationInstruction& operation) {
  EphemeralRelation& runtime = Relation(operation.relation);
  const auto key = std::span<const SqlValue>{registers_}.subspan(operation.first_key.value(),
                                                                 operation.key_count);
  auto erased = runtime.EraseValues(key);
  if (!erased.has_value()) {
    return std::unexpected(std::move(erased.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const RewindRelationInstruction& operation) {
  EphemeralRelation& runtime = Relation(operation.relation);
  auto rewound = runtime.Rewind();
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (runtime.state() == EphemeralRelationState::Exhausted) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ReadRelationFieldInstruction& operation) {
  const EphemeralRelation& runtime = Relation(operation.relation);
  auto record = runtime.current_record();
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  auto field = record->field(operation.field);
  if (!field.has_value()) {
    return std::unexpected(std::move(field.error()));
  }
  return SetRecordField(operation.output, *field);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const NextRelationInstruction& operation) {
  EphemeralRelation& runtime = Relation(operation.relation);
  auto advanced = runtime.Next();
  if (!advanced.has_value()) {
    return std::unexpected(std::move(advanced.error()));
  }
  if (*advanced) {
    program_counter_ = operation.next_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const PopRelationInstruction& operation) {
  EphemeralRelation& runtime = Relation(operation.relation);
  const auto output = std::span<SqlValue>{registers_}.subspan(operation.first_output.value(),
                                                              operation.output_count);
  auto popped = runtime.PopFirst(output);
  if (!popped.has_value()) {
    return std::unexpected(std::move(popped.error()));
  }
  if (!*popped) {
    program_counter_ = operation.empty_target.value();
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResetRelationInstruction& operation) {
  EphemeralRelation& runtime = Relation(operation.relation);
  InvalidateRelationBorrower(operation.relation);
  auto reset = runtime.Reset();
  if (!reset.has_value()) {
    return std::unexpected(std::move(reset.error()));
  }
  ClearRelationSubtypes(operation.relation);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseRelationInstruction& operation) {
  std::optional<EphemeralRelation>& slot = relations_[operation.relation.value()];
  InvalidateRelationBorrower(operation.relation);
  ClearRelationSubtypes(operation.relation);
  VerifiedOpen(slot).Close();
  slot.reset();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CheckRelationLookupInstruction& operation) {
  const EphemeralRelation& relation = Relation(operation.relation);
  const EphemeralRelationState state = relation.state();
  if (state == EphemeralRelationState::Writing) {
    return std::nullopt;
  }
  assert(state == EphemeralRelationState::LookupReady ||
         state == EphemeralRelationState::LookupPositioned);
  program_counter_ = relation.record_count() == 0U ? operation.empty_target.value()
                                                   : operation.ready_target.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t address,
                                 const CheckRelationMembershipInstruction& operation) {
  const auto& runtime = relations_[operation.relation.value()];
  if (!runtime.has_value()) {
    return Execute(address, OpenRelationInstruction{.relation = operation.relation});
  }
  assert(runtime->state() == EphemeralRelationState::LookupReady);
  program_counter_ = operation.ready_target.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t,
                                 const ProbeRelationMembershipInstruction& operation) {
  EphemeralRelation& relation = Relation(operation.relation);
  assert(relation.state() == EphemeralRelationState::LookupReady);
  const SqlValue& key = registers_[operation.key.value()];
  if (key.type() == SqlValueType::Null) {
    program_counter_ = relation.record_count() == 0U ? operation.missing_target.value()
                                                     : operation.null_target.value();
    return std::nullopt;
  }
  auto contained = relation.Contains(std::span<const SqlValue>{&key, 1});
  if (!contained.has_value()) {
    return std::unexpected(std::move(contained.error()));
  }
  if (*contained) {
    program_counter_ = operation.found_target.value();
    return std::nullopt;
  }
  if (operation.missing_target == operation.null_target) {
    program_counter_ = operation.missing_target.value();
    return std::nullopt;
  }
  auto has_null = relation.HasNullKey();
  if (!has_null.has_value()) {
    return std::unexpected(std::move(has_null.error()));
  }
  program_counter_ = *has_null ? operation.null_target.value() : operation.missing_target.value();
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const SealRelationInstruction& operation) {
  EphemeralRelation& relation = Relation(operation.relation);
  InvalidateRelationBorrower(operation.relation);
  auto sealed = relation.SealForLookup();
  if (!sealed.has_value()) {
    return std::unexpected(std::move(sealed.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CompareRecordsInstruction& operation) {
  const RecordComparisonDescriptor& descriptor = program_->record_comparison(operation.comparison);
  const auto left = std::span<const SqlValue>{registers_}.subspan(operation.left_first.value(),
                                                                  descriptor.field_count);
  const auto right = std::span<const SqlValue>{registers_}.subspan(operation.right_first.value(),
                                                                   descriptor.field_count);
  const auto& columns = record_comparison_columns_[operation.comparison.value()];
  auto comparison = CompareRecordValues(left, right, columns);
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  const std::int64_t result = *comparison == std::weak_ordering::less
                                  ? -1
                                  : (*comparison == std::weak_ordering::greater ? 1 : 0);
  return SetRegister(operation.output, result);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const HaltInstruction&) {
  ClearExecution();
  state_ = VmState::Done;
  return VmStep::Done;
}
DispatchResult Vm::Impl::CopyRegister(RegisterId destination, const SqlValue& source) {
  if (ValueByteSize(source) > limits_.maximum_value_bytes) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "value exceeds the VM value limit"));
  }
  auto copied = SqlValueAccess::Copy(registers_[destination.value()], source);
  if (!copied.has_value()) {
    return std::unexpected(std::move(copied.error()));
  }
  return std::nullopt;
}
void Vm::Impl::InitWindowSubtypeTracking() noexcept {
  for (const Instruction& insn : program_->instructions()) {
    if (const auto* ev = InstructionAs<EvaluateWindowInstruction>(&insn); ev != nullptr) {
      if (ev->input_relation.value() < relation_subtypes_.size()) {
        relation_subtypes_[ev->input_relation.value()].track = true;
      }
      if (ev->output_relation.value() < relation_subtypes_.size()) {
        relation_subtypes_[ev->output_relation.value()].track = true;
      }
    }
  }
}
void Vm::Impl::MoveRegisters(RegisterId first_input, RegisterId first_output,
                             std::uint32_t count) noexcept {
  for (std::uint32_t index = 0; index < count; ++index) {
    registers_[first_output.value() + index] = std::move(registers_[first_input.value() + index]);
  }
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const MoveInstruction& operation) {
  MoveRegisters(operation.first_input, operation.first_output, operation.count);
  return std::nullopt;
}
DispatchResult Vm::Impl::SetNullRegister(RegisterId destination) {
  SqlValueAccess::SetNull(registers_[destination.value()]);
  return std::nullopt;
}
DispatchResult Vm::Impl::SetRegister(RegisterId destination, std::int64_t value) {
  SqlValueAccess::SetInteger(registers_[destination.value()], value);
  return std::nullopt;
}
DispatchResult Vm::Impl::SetRegister(RegisterId destination, double value) {
  SqlValueAccess::SetReal(registers_[destination.value()], value);
  return std::nullopt;
}
DispatchResult Vm::Impl::SetRegister(RegisterId destination, SqlTruthValue value) {
  switch (value) {
    case SqlTruthValue::Null:
      return SetNullRegister(destination);
    case SqlTruthValue::False:
      return SetRegister(destination, std::int64_t{0});
    case SqlTruthValue::True:
      return SetRegister(destination, std::int64_t{1});
  }
  assert(false && "unknown SQL truth value");
  std::unreachable();
}
DispatchResult Vm::Impl::SetRegister(RegisterId destination, SqlValue value) {
  const std::uint8_t st = value.subtype();
  switch (value.type()) {
    case SqlValueType::Null:
      if (value.has_pointer()) {
        registers_[destination.value()] = std::move(value);
        registers_[destination.value()].set_subtype(st);
        return std::nullopt;
      }
      SqlValueAccess::SetNull(registers_[destination.value()]);
      registers_[destination.value()].set_subtype(st);
      return std::nullopt;
    case SqlValueType::Integer:
      SqlValueAccess::SetInteger(registers_[destination.value()], SqlValueAccess::Integer(value));
      registers_[destination.value()].set_subtype(st);
      return std::nullopt;
    case SqlValueType::Real:
      SqlValueAccess::SetReal(registers_[destination.value()], SqlValueAccess::Real(value));
      registers_[destination.value()].set_subtype(st);
      return std::nullopt;
    case SqlValueType::Text:
    case SqlValueType::Blob:
      if (ValueByteSize(value) > limits_.maximum_value_bytes) {
        return std::unexpected(VmError(ErrorCode::TooLarge, "value exceeds the VM value limit"));
      }
      registers_[destination.value()] = std::move(value);
      return std::nullopt;
  }
  assert(false && "unknown SQL value type");
  std::unreachable();
}
DispatchResult Vm::Impl::SetRecordField(RegisterId destination, const RecordFieldView& field) {
  SqlValue& target = registers_[destination.value()];
  Status copied;
  switch (field.type()) {
    case SqlValueType::Null:
      SqlValueAccess::SetNull(target);
      break;
    case SqlValueType::Integer:
      SqlValueAccess::SetInteger(target, VerifiedOpen(field.integer_value()));
      break;
    case SqlValueType::Real:
      SqlValueAccess::SetReal(target, VerifiedOpen(field.real_value()));
      break;
    case SqlValueType::Text: {
      const Utf8View text = VerifiedOpen(field.text_value());
      if (text.size_bytes() > limits_.maximum_value_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "record text field exceeds the VM value limit"));
      }
      copied = SqlValueAccess::CopyText(target, text);
      break;
    }
    case SqlValueType::Blob: {
      const ByteView blob = VerifiedOpen(field.blob_value());
      if (blob.size() > limits_.maximum_value_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "record blob field exceeds the VM value limit"));
      }
      copied = SqlValueAccess::CopyBlob(target, blob);
      break;
    }
  }
  if (!copied.has_value()) {
    return std::unexpected(std::move(copied.error()));
  }
  return std::nullopt;
}
const SqlValue& Vm::Impl::Register(RegisterId register_id) const noexcept {
  return registers_[register_id.value()];
}
RuntimeCursor& Vm::Impl::Cursor(CursorId cursor_id) noexcept { return cursors_[cursor_id.value()]; }
EphemeralRelation& Vm::Impl::Relation(RelationId id) noexcept {
  return VerifiedOpen(relations_[id.value()]);
}
void Vm::Impl::InvalidateRelationBorrower(RelationId id) noexcept {
  if (const std::optional<CursorId> borrower = program_->relation_borrower(id);
      borrower.has_value()) {
    Cursor(*borrower).ClearRecordCache();
  }
}
Result<bool> Vm::Impl::TryOpenPeekSingleRowCursor(CursorId cursor_id) {
  RuntimeCursor& rt = Cursor(cursor_id);
  if (!rt.peek_single_row_eligible || (writer_ == nullptr && database_ == nullptr)) {
    return false;
  }
  const ReadCursorDescriptor& desc = program_->cursor(cursor_id);
  if (writer_ == nullptr && (pager_ == nullptr || pager_->TryPeekCachedFrame(PageNumber(
                                                      desc.root_page.value())) == nullptr)) {
    return false;
  }
  rt.row_state = RuntimeCursor::RowState::Ordinary;
  rt.row_bytes = {};
  rt.column_cache_status = 0;
  rt.fast_row_counter = 0;
  rt.has_fast_local_row = false;
  rt.has_fast_rowid = false;
  rt.fast_columns_ready = false;
  rt.has_deferred_peek_rowid = false;
  if (rt.column_cache.bytes) {
    rt.column_cache.bytes.reset();
  }
  if (rt.columns.prepared_field_count() != desc.record_field_count) {
    auto prepared = rt.columns.Prepare(desc.record_field_count);
    if (!prepared.has_value()) {
      return std::unexpected(std::move(prepared.error()));
    }
  }
  if (!rt.peek_single_row_active) {
    rt.peek_single_row_active = true;
    ++peek_single_row_active_count_;
  }
  rt.peek_single_row_rowid.reset();
  rt.peek_leaf_cache.Reset();
  return true;
}

bool Vm::Impl::TryPeekSingleRowLookup(CursorId cursor_id, std::int64_t key_int, bool& found_out) {
  RuntimeCursor& rt = Cursor(cursor_id);
  const PageNumber root_page(program_->cursor(cursor_id).root_page.value());
  ByteView local_payload{};
  if (writer_ != nullptr) {
    if (TryMatchTableLeafPayload(root_page, key_int, local_payload)) [[likely]] {
      found_out = true;
      rt.ClearRecordCache();
      rt.row_state = RuntimeCursor::RowState::Ordinary;
      rt.peek_single_row_rowid = key_int;
      PrimeFastLocalRow(rt, local_payload, key_int);
      return true;
    }
    const std::optional<TableLeafHint> leaf_hint = TryMatchTableLeafHint(root_page, key_int);
    TableLeafHint new_hint{};
    if (!writer_->TryPeekTableRowFast(root_page, key_int, leaf_hint, found_out, local_payload,
                                      &new_hint)) {
      return false;
    }
    rt.ClearRecordCache();
    rt.row_state = RuntimeCursor::RowState::Ordinary;
    if (!found_out) {
      rt.peek_single_row_rowid.reset();
    } else {
      rt.peek_single_row_rowid = key_int;
      PrimeFastLocalRow(rt, local_payload, key_int);
      RecordTableLeafHint(root_page, new_hint, key_int);
    }
    return true;
  }
  if (database_ == nullptr || !database_->TryPeekTableRowFast(root_page, key_int, found_out,
                                                              local_payload, &rt.peek_leaf_cache)) {
    return false;
  }
  rt.ClearRecordCache();
  rt.row_state = RuntimeCursor::RowState::Ordinary;
  if (!found_out) {
    rt.peek_single_row_rowid.reset();
  } else {
    rt.peek_single_row_rowid = key_int;
    PrimeFastLocalRow(rt, local_payload, key_int);
  }
  return true;
}

Result<TableBtreeWriter*> Vm::Impl::RequireTableWriter(WriteCursorId cursor_id) {
  RuntimeWriteCursor& runtime = WriteCursor(cursor_id);
  if (runtime.table.has_value()) {
    return &*runtime.table;
  }
  if (!runtime.fast_open) {
    return std::unexpected(VmError(ErrorCode::Misuse, "table write cursor is not open"));
  }
  const WriteCursorDescriptor& desc = program_->write_cursor(cursor_id);
  TransactionWriter* const target_writer = WriterFor(desc.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "write cursor requires a transaction writer"));
  }
  const PageNumber root_page(desc.root_page.value());
  if (!target_writer->TryOpenTableBtreeFast(root_page, runtime.table)) {
    auto opened = target_writer->OpenTableBtree(root_page);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    runtime.table = std::move(*opened);
  }
  if (!runtime.table.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::Internal, "table write cursor failed to materialize"));
  }
  return &*runtime.table;
}

Result<IndexBtreeWriter*> Vm::Impl::RequireIndexWriter(WriteCursorId cursor_id) {
  RuntimeWriteCursor& runtime = WriteCursor(cursor_id);
  if (runtime.index.has_value()) {
    return &*runtime.index;
  }
  if (!runtime.fast_open) {
    return std::unexpected(VmError(ErrorCode::Misuse, "index write cursor is not open"));
  }
  const WriteCursorDescriptor& desc = program_->write_cursor(cursor_id);
  TransactionWriter* const target_writer = WriterFor(desc.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "write cursor requires a transaction writer"));
  }
  if (!runtime.cached_index_info.has_value()) {
    const std::size_t native_key_count =
        desc.unique_not_null ? desc.key_term_count : desc.index_columns.size();
    auto info = RuntimeIndexInfo(desc.index_columns, native_key_count);
    if (!info.has_value()) {
      return std::unexpected(std::move(info.error()));
    }
    runtime.cached_index_info.emplace(std::move(*info));
  }
  const PageNumber root_page(desc.root_page.value());
  if (!target_writer->TryOpenIndexBtreeFast(root_page, *runtime.cached_index_info, runtime.index)) {
    auto opened = target_writer->OpenIndexBtree(root_page, *runtime.cached_index_info);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    runtime.index = std::move(*opened);
  }
  if (!runtime.index.has_value()) {
    return std::unexpected(
        VmError(ErrorCode::Internal, "index write cursor failed to materialize"));
  }
  return &*runtime.index;
}

Status Vm::Impl::MaterializePeekSingleRowCursor(CursorId cursor_id,
                                                std::optional<std::int64_t> seek_rowid) {
  RuntimeCursor& rt = Cursor(cursor_id);
  if (!rt.peek_single_row_active) {
    return {};
  }
  DeactivatePeekSingleRowCursor(rt);
  auto opened = Execute(0U, OpenReadCursorInstruction{.cursor = cursor_id});
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  if (seek_rowid.has_value()) {
    auto& tbl = rt.VerifiedStorage<TableBtreeCursor>();
    auto sought = tbl.Seek(*seek_rowid, BtreeSeekMode::Equal);
    if (!sought.has_value()) {
      return std::unexpected(std::move(sought.error()));
    }
    if (!*sought) {
      rt.row_state = RuntimeCursor::RowState::DeletedNull;
    }
  }
  return {};
}

RuntimeWriteCursor& Vm::Impl::WriteCursor(WriteCursorId cursor_id) noexcept {
  return write_cursors_[cursor_id.value()];
}
bool Vm::Impl::HasPhysicalNeighbor(const RuntimeCursor& runtime) noexcept {
  if (const auto* cursor = std::get_if<TableBtreeCursor>(&runtime.storage); cursor != nullptr) {
    return cursor->HasPosition();
  }
  if (const auto* cursor = std::get_if<TableBtreeMutationCursor>(&runtime.storage);
      cursor != nullptr) {
    return cursor->HasPosition();
  }
  if (const auto* cursor = std::get_if<IndexBtreeCursor>(&runtime.storage); cursor != nullptr) {
    return cursor->HasPosition();
  }
  return false;
}
Status Vm::Impl::RestoreMovedCursor(RuntimeCursor& runtime) {
  if (runtime.row_state == RuntimeCursor::RowState::VirtualNull) {
    return {};
  }
  return std::visit(
      [&runtime](auto& cursor) -> Status {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, TableBtreeCursor> ||
                      std::is_same_v<T, TableBtreeMutationCursor> ||
                      std::is_same_v<T, IndexBtreeCursor>) {
          if (!cursor.HasMoved()) {
            return {};
          }
          const bool deleted = runtime.row_state == RuntimeCursor::RowState::DeletedNull;
          runtime.ClearRecordCache();
          runtime.column_cache.bytes.reset();
          auto restored = cursor.RestorePosition();
          if (!restored.has_value()) {
            return std::unexpected(std::move(restored.error()));
          }
          if (deleted || !*restored) {
            runtime.row_state = RuntimeCursor::RowState::DeletedNull;
          }
        }
        return {};
      },
      runtime.storage);
}
Result<bool> Vm::Impl::PrepareCursorStep(RuntimeCursor& runtime) {
  if (runtime.row_state == RuntimeCursor::RowState::VirtualNull) {
    return false;
  }
  if (runtime.row_state == RuntimeCursor::RowState::DeletedNull) {
    auto restored = RestoreMovedCursor(runtime);
    if (!restored.has_value()) {
      return std::unexpected(std::move(restored.error()));
    }
    return HasPhysicalNeighbor(runtime);
  }
  return true;
}
Result<std::pair<ByteView, ByteCount>> Vm::Impl::BorrowRecordPayload(RuntimeCursor& runtime) {
  if (const auto* tbl = std::get_if<TableBtreeCursor>(&runtime.storage); tbl != nullptr) {
    auto payload = tbl->payload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    return std::pair{payload->local_bytes(), payload->size()};
  }
  if (const auto* idx = std::get_if<IndexBtreeCursor>(&runtime.storage); idx != nullptr) {
    auto payload = idx->payload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    return std::pair{payload->local_bytes(), payload->size()};
  }
  return std::visit(
      [this](auto& cursor) -> Result<std::pair<ByteView, ByteCount>> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, std::unique_ptr<VirtualTableCursor>>) {
          assert(false && "BytecodeProgram::Build proves open record-backed cursor");
          std::unreachable();
        } else if constexpr (std::is_same_v<T, RelationId>) {
          auto record = Relation(cursor).current_record();
          if (!record.has_value()) {
            return std::unexpected(std::move(record.error()));
          }
          const ByteView encoded = record->encoded();
          return std::pair{encoded, ByteCount{encoded.size()}};
        } else {
          auto payload = cursor.payload();
          if (!payload.has_value()) {
            return std::unexpected(std::move(payload.error()));
          }
          return std::pair{payload->local_bytes(), payload->size()};
        }
      },
      runtime.storage);
}
Status Vm::Impl::ReadRecordPayload(RuntimeCursor& runtime, ByteOffset offset,
                                   MutableByteView destination) {
  return std::visit(
      [offset, destination](auto& cursor) -> Status {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, TableBtreeCursor> || std::is_same_v<T, IndexBtreeCursor> ||
                      std::is_same_v<T, TableBtreeMutationCursor>) {
          return cursor.ReadPayload(offset, destination);
        } else {
          assert(false && "nonlocal record read requires a B-tree cursor");
          std::unreachable();
        }
      },
      runtime.storage);
}
Result<std::optional<RecordColumnField>> Vm::Impl::ReadRecordFieldLayout(
    RuntimeCursor& runtime, std::uint32_t field_index) {
  if (runtime.column_cache_status != column_cache_counter_) {
    auto payload = BorrowRecordPayload(runtime);
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    auto reset = runtime.columns.Reset(payload->first, payload->second, record_options_);
    if (!reset.has_value()) {
      return std::unexpected(std::move(reset.error()));
    }
    runtime.row_bytes = payload->first;
    runtime.column_cache_status = column_cache_counter_;
  }
  ByteView header = runtime.row_bytes;
  ByteBuffer scratch;
  const std::size_t size = runtime.columns.header_size().value();
  if (runtime.columns.needs_header(field_index) && header.size() < size) {
    scratch = ByteBuffer{ByteCount{size + 1U}};
    auto read = ReadRecordPayload(runtime, ByteOffset{}, scratch.mutable_view().first(size));
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    header = scratch.view().first(size);
  }
  return runtime.columns.field(field_index, header);
}
Result<bool> Vm::Impl::ReadSharedRecordField(RuntimeCursor& runtime, std::uint32_t field_index,
                                             const RecordColumnField& field, RegisterId output) {
  auto offset = std::visit(
      [](auto& cursor) -> Result<FileOffset> {
        using T = std::remove_cvref_t<decltype(cursor)>;
        if constexpr (std::is_same_v<T, TableBtreeCursor> ||
                      std::is_same_v<T, TableBtreeMutationCursor>) {
          return cursor.payload_offset();
        } else {
          assert(false && "shared column requires a table cursor");
          std::unreachable();
        }
      },
      runtime.storage);
  if (!offset.has_value()) {
    return std::unexpected(std::move(offset.error()));
  }
  RuntimeColumnCache& cache = runtime.column_cache;
  if (!cache.bytes || cache.column != field_index ||
      cache.row_cache_counter != column_cache_counter_ ||
      cache.table_write_counter != column_write_counter_ || cache.payload_offset != *offset) {
    cache.bytes.reset();
    const std::size_t size = field.size.value();
    const std::size_t trailing = SqlValueAccess::kSharedColumnTerminatorBytes.value();
    if (size > std::numeric_limits<std::uint32_t>::max() ||
        size > std::numeric_limits<std::size_t>::max() - trailing) {
      return std::unexpected(
          VmError(ErrorCode::TooLarge, "shared column length exceeds the size limit"));
    }
    ByteBuffer bytes{ByteCount{size + trailing}};
    auto read = ReadRecordPayload(runtime, field.offset, bytes.mutable_view().first(size));
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    std::ranges::fill(bytes.mutable_view().subspan(size, trailing), std::byte{});
    cache.column = field_index;
    cache.row_cache_counter = column_cache_counter_;
    cache.table_write_counter = column_write_counter_;
    cache.payload_offset = *offset;
    cache.bytes = SharedByteBuffer::FromBuffer(std::move(bytes));
  }
  SqlValueAccess::ShareColumnBytes(
      registers_[output.value()], cache.bytes, field.size,
      (field.serial_type & 1U) != 0U ? SqlValueType::Text : SqlValueType::Blob);
  return true;
}
Result<bool> Vm::Impl::ReadRecordField(RuntimeCursor& runtime, std::uint32_t field_index,
                                       RegisterId output, ColumnFunctionConsumer* consumer) {
  auto layout = ReadRecordFieldLayout(runtime, field_index);
  if (!layout.has_value()) {
    return std::unexpected(std::move(layout.error()));
  }
  if (!layout->has_value()) {
    return false;
  }
  const RecordColumnField& field = **layout;
  const std::size_t size = field.size.value();
  const bool local = field.offset.value() <= runtime.row_bytes.size() &&
                     size <= runtime.row_bytes.size() - field.offset.value();
  if (!local && consumer != nullptr) {
    SqlValueType type = field.type();
    if (consumer->real_affinity && type == SqlValueType::Integer) {
      type = SqlValueType::Real;
    }
    auto value = consumer->function.InvokeColumnMetadata(type, field.size);
    if (!value.has_value()) {
      return std::unexpected(std::move(value.error()));
    }
    if (value->has_value()) {
      SqlValueAccess::SetNull(registers_[output.value()]);
      auto stored = SetRegister(consumer->output, std::move(**value));
      if (!stored.has_value()) {
        return std::unexpected(std::move(stored.error()));
      }
      consumer->completed = true;
      return true;
    }
  }
  if (size > limits_.maximum_value_bytes) {
    return std::unexpected(VmError(ErrorCode::TooLarge, "record field exceeds the VM value limit"));
  }
  ByteView encoded;
  std::array<std::byte, sizeof(std::uint64_t)> scalar{};
  if (size == 0U) {
    encoded = {};
  } else if (local) {
    encoded = runtime.row_bytes.subspan(field.offset.value(), size);
  } else if (field.serial_type < kVariableSerialTypeBase) {
    if (size > scalar.size()) {
      std::terminate();
    }
    auto read = ReadRecordPayload(runtime, field.offset, MutableByteView{scalar}.first(size));
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    encoded = ByteView{scalar}.first(size);
  } else {
    if (size > kSharedColumnThresholdBytes &&
        (std::holds_alternative<TableBtreeCursor>(runtime.storage) ||
         std::holds_alternative<TableBtreeMutationCursor>(runtime.storage))) {
      return ReadSharedRecordField(runtime, field_index, field, output);
    }
    SqlValue& target = registers_[output.value()];
    auto destination = SqlValueAccess::PrepareBytes(target, field.size);
    if (!destination.has_value()) {
      return std::unexpected(std::move(destination.error()));
    }
    auto read = ReadRecordPayload(runtime, field.offset, *destination);
    if (!read.has_value()) {
      return std::unexpected(std::move(read.error()));
    }
    SqlValueAccess::CommitBytes(
        target, field.size,
        (field.serial_type & 1U) != 0U ? SqlValueType::Text : SqlValueType::Blob);
    return true;
  }
  auto decoded = RecordFieldView::ParseColumn(field.serial_type, encoded);
  if (!decoded.has_value()) {
    return std::unexpected(std::move(decoded.error()));
  }
  auto stored = SetRecordField(output, *decoded);
  if (!stored.has_value()) {
    return std::unexpected(std::move(stored.error()));
  }
  return true;
}
void Vm::Impl::ClearRow() noexcept {
  row_first_ = 0;
  row_count_ = 0;
}
Result<StatementTemporaryStorage*> Vm::Impl::EnsureStatementTemporaryStorage() {
  if (temporary_storage_ == nullptr) {
    return std::unexpected(
        VmError(ErrorCode::Misuse, "temporary bytecode requires temporary storage"));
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
    return std::unexpected(VmError(ErrorCode::Misuse, "an active database snapshot is required"));
  }
  if (!catalog_generation.has_value() || *catalog_generation != expected.generation) {
    schema_expired_ = true;
    return std::unexpected(
        VmError(ErrorCode::SchemaChanged, "the bytecode catalog generation is stale"));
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
        VmError(ErrorCode::SchemaChanged, "the bytecode schema version is stale"));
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
        VmError(ErrorCode::Protocol, "the VM currently supports only UTF-8 databases"));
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
  temporary_storage_ = nullptr;
  interrupt_flag_ = nullptr;
  progress_handler_ = nullptr;
  update_hook_ = nullptr;
  progress_op_accum_ = 0U;
  attached_data_version_.reset();
  return true;
}

bool Vm::Impl::TryBindInt64Fast(ParameterId parameter, std::int64_t value) noexcept {
  if (state_ != VmState::Ready || parameter.value() >= parameters_.size()) {
    return false;
  }
  SqlValueAccess::SetInteger(parameters_[parameter.value()], value);
  return true;
}

bool Vm::Impl::TryBindTextFast(ParameterId parameter, std::string_view text) noexcept {
  if (state_ != VmState::Ready || parameter.value() >= parameters_.size() ||
      text.size() > limits_.maximum_value_bytes) {
    return false;
  }
  SqlValue& dst = parameters_[parameter.value()];
  if (SqlValueAccess::TryCopySmallText(dst, text)) [[likely]] {
    return true;
  }
  return SqlValueAccess::CopyText(dst, Utf8View{text}).has_value();
}

bool Vm::Impl::TryResetFast() noexcept {
  if (state_ != VmState::Done || pager_ != nullptr || execution_dirty_ || !rowid_list_.empty() ||
      pending_fast_error_.has_value()) {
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
    return std::unexpected(VmError(ErrorCode::Misuse, "cannot initialize a live coroutine"));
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
    return std::unexpected(VmError(ErrorCode::Misuse, "coroutine is not resumable"));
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
    return std::unexpected(VmError(ErrorCode::Misuse, "coroutine cannot yield here"));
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
    return std::unexpected(VmError(ErrorCode::Misuse, "coroutine cannot end here"));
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
      return std::unexpected(VmError(ErrorCode::Misuse, "cannot cancel a running coroutine"));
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
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(runtime.function != nullptr && runtime.collation != nullptr && !runtime.state.has_value());
  runtime.state.emplace(runtime.function->CreateState());
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Open);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const StepAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(runtime.function != nullptr && runtime.collation != nullptr);
  AggregateState& state = VerifiedOpen(runtime.state);
  assert(!state.finalized());
  const AggregateDescriptor& descriptor = program_->aggregate(operation.aggregate);
  const std::span<const SqlValue> arguments =
      descriptor.argument_count == 0U
          ? std::span<const SqlValue>{}
          : std::span<const SqlValue>{registers_}.subspan(operation.first_argument.value(),
                                                          descriptor.argument_count);
  const AggregateFunctionContext context(*runtime.collation,
                                         ByteCount{limits_.maximum_value_bytes});
  auto effect = runtime.function->Step(state, context, arguments);
  if (!effect.has_value()) {
    return std::unexpected(std::move(effect.error()));
  }
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Step);
  if (!operation.effect_output.has_value()) {
    return std::nullopt;
  }
  BytecodeAggregateStepEffect output = BytecodeAggregateStepEffect::NoRepresentativePreference;
  switch (*effect) {
    case AggregateStepEffect::NoRepresentativePreference:
      break;
    case AggregateStepEffect::KeepRepresentative:
      output = BytecodeAggregateStepEffect::KeepRepresentative;
      break;
    case AggregateStepEffect::ReplaceRepresentative:
      output = BytecodeAggregateStepEffect::ReplaceRepresentative;
      break;
  }
  return SetRegister(*operation.effect_output, static_cast<std::int64_t>(output));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const FinalizeAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(runtime.function != nullptr);
  AggregateState& state = VerifiedOpen(runtime.state);
  assert(!state.finalized());
  bool overflowed = false;
  auto result =
      runtime.function->Finalize(state, runtime.defer_integer_overflow ? &overflowed : nullptr);
  if (!result.has_value()) {
    return std::unexpected(std::move(result.error()));
  }
  if (overflowed) {
    deferred_sum_overflow_ = true;
  }
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Finalize);
  return SetRegister(operation.output, std::move(*result));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const ResetAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  AggregateState& state = VerifiedOpen(runtime.state);
  assert(state.finalized());
  state.Reset();
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Reset);
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const CloseAggregateInstruction& operation) {
  RuntimeAggregate& runtime = aggregates_[operation.aggregate.value()];
  assert(VerifiedOpen(runtime.state).finalized());
  runtime.state.reset();
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Close);
  return std::nullopt;
}

bool Vm::Impl::ExecFastAggregateControl(const vm_detail::FastOp& op, std::uint64_t step_count) {
  RuntimeAggregate& rt = aggregates_[op.a];
  if (op.flags == vm_detail::kFastOpFlagAggOpen) {
    rt.state.emplace(rt.function->CreateState());
    MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Open);
    return true;
  }
  if (op.flags == vm_detail::kFastOpFlagAggFinalize) {
    AggregateState& state = VerifiedOpen(rt.state);
    if (rt.function->TryFinalizeFast(state, registers_[op.c])) [[likely]] {
      MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Finalize);
      return true;
    }
    bool overflowed = false;
    auto res = rt.function->Finalize(state, rt.defer_integer_overflow ? &overflowed : nullptr);
    if (!res.has_value()) [[unlikely]] {
      static_cast<void>(FailFastStep(op.orig_pc, std::move(res.error()), step_count));
      return false;
    }
    if (overflowed) {
      deferred_sum_overflow_ = true;
    }
    MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Finalize);
    if (res->type() == SqlValueType::Integer && res->subtype() == 0U) [[likely]] {
      SqlValueAccess::SetInteger(registers_[op.c], SqlValueAccess::Integer(*res));
    } else if (auto st = SetRegister(RegisterId{op.c}, std::move(*res)); !st.has_value()) {
      static_cast<void>(FailFastStep(op.orig_pc, std::move(st.error()), step_count));
      return false;
    }
    return true;
  }
  if (op.flags == vm_detail::kFastOpFlagAggReset) {
    VerifiedOpen(rt.state).Reset();
    MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Reset);
    return true;
  }
  rt.state.reset();
  MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Close);
  return true;
}

Status Vm::Bind(ParameterId parameter, const SqlValue& value) {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "cannot bind a moved-from VM"));
    }
    return impl_->Bind(parameter, value);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::BindInt64(ParameterId parameter, std::int64_t value) {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "cannot bind a moved-from VM"));
    }
    return impl_->BindInt64(parameter, value);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::TransferBindingsFrom(Vm& source) {
  try {
    if (impl_ == nullptr || source.impl_ == nullptr) {
      return std::unexpected(VmError(ErrorCode::Misuse, "binding transfer requires valid VMs"));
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
          VmError(ErrorCode::Misuse, "cannot clear bindings on a moved-from VM"));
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
          VmError(ErrorCode::Misuse, "cannot attach execution context to a moved-from VM"));
    }
    return impl_->AttachExecutionContext(context);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status Vm::Impl::Initialize() {
  if (functions_ == nullptr) {
    return std::unexpected(VmError(ErrorCode::Misuse, "VM environment is incomplete"));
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
            VmError(ErrorCode::Misuse, "VM environment contains a null collation"));
      }
    }
  }
  const ProgramExecutionSummary& summary = program_->execution_summary();
  if (summary.has_max_constant_bytes) [[likely]] {
    if (summary.max_constant_bytes > limits_.maximum_value_bytes) [[unlikely]] {
      return std::unexpected(
          VmError(ErrorCode::TooLarge, "bytecode constant exceeds the VM value limit"));
    }
  } else if (limits_.maximum_value_bytes < 8U) [[unlikely]] {
    for (const SqlValue& constant : program_->constants()) {
      if (ValueByteSize(constant) > limits_.maximum_value_bytes) {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "bytecode constant exceeds the VM value limit"));
      }
    }
  } else {
    for (const SqlValue& constant : program_->constants()) {
      const SqlValueType type = constant.type();
      if ((type == SqlValueType::Text || type == SqlValueType::Blob) &&
          ValueByteSize(constant) > limits_.maximum_value_bytes) [[unlikely]] {
        return std::unexpected(
            VmError(ErrorCode::TooLarge, "bytecode constant exceeds the VM value limit"));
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
        columns.push_back(RecordValueComparisonKey{
            .field_index = key.field_index, .ordering = RuntimeOrderingColumn(key.ordering)});
      }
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
    for (std::size_t index = 0; index < program_->hash_groups().size(); ++index) {
      const HashGroupDescriptor& desc = program_->hash_groups()[index];
      vm_detail::ResolvedHashGroupConfig& cfg = hash_group_configs_[index];
      cfg.key_columns.clear();
      cfg.key_columns.reserve(desc.key_columns.size());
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
      cfg.single_binary_key = cfg.key_count == 1U &&
                              cfg.key_columns[0].kind == vm_detail::HashGroupCollationKind::Binary;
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
      cfg.single_binary_key = cfg.key_count == 1U &&
                              cfg.key_columns[0].kind == vm_detail::HashJoinCollationKind::Binary;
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

Status Vm::DetachExecutionContext() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(
          VmError(ErrorCode::Misuse, "cannot detach execution context from a moved-from VM"));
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
