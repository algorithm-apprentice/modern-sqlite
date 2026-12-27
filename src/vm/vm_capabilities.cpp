#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::ColumnFunctionConsumer;
using vm_detail::DispatchResult;
using vm_detail::kSharedColumnThresholdBytes;
using vm_detail::RuntimeColumnCache;
using vm_detail::RuntimeCursor;
using vm_detail::RuntimeIndexRefill;
using vm_detail::RuntimeWriteCursor;
using vm_detail::ValueByteSize;
using vm_detail::VerifiedOpen;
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
    return std::unexpected(Error::Create(ErrorCode::TypeMismatch, "sorter record is not a BLOB"));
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
          Error::Create(ErrorCode::Misuse, "index refill requires an unused index writer"));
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
        Error::Create(ErrorCode::TypeMismatch, "top-N bound must be a nonnegative integer"));
  }
  const auto unsigned_bound = static_cast<std::uint64_t>(*bound);
  if (unsigned_bound > std::numeric_limits<std::size_t>::max()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "top-N bound is too large"));
  }
  return static_cast<std::size_t>(unsigned_bound);
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const OpenTopNInstruction& operation) {
  if (temporary_storage_ == nullptr) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "top-N bytecode requires temporary storage"));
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
Status Vm::Impl::InsertTopNValues(TopNId top_n, std::span<const SqlValue> values) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[top_n.value()]);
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
    return runtime.InsertEncoded(ByteView{stack_buffer}.first(written->value()));
  }
  auto encoded = EncodeRecord(values, record_options_);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  return runtime.Insert(std::move(*encoded));
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertTopNInstruction& operation) {
  const auto values = std::span<const SqlValue>{registers_}.subspan(operation.first_value.value(),
                                                                    operation.value_count);
  auto inserted = InsertTopNValues(operation.top_n, values);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return std::nullopt;
}
DispatchResult Vm::Impl::Execute(std::uint32_t, const InsertEncodedTopNInstruction& operation) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[operation.top_n.value()]);
  const SqlValue& record = Register(operation.record);
  if (record.type() != SqlValueType::Blob) {
    return std::unexpected(Error::Create(ErrorCode::TypeMismatch, "top-N record is not a BLOB"));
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
  bool used_slow = false;
  vm_detail::RuntimeHashGroup::FastMissHint miss{};
  if (runtime.TryStepFastIntHit(values, stepped, &used_slow) ||
      runtime.TryStepFastTextHit(values, stepped, &used_slow, &miss)) {
    if (!used_slow) {
      last_execute_was_pure_fast_ = true;
    }
  } else {
    stepped = runtime.Step(
        values, [this]() { return EnsureStatementTemporaryStorage(); },
        miss.valid ? &miss : nullptr);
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
        Error::Create(ErrorCode::TooLarge, "hash-group field exceeds the VM value limit"));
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
        Error::Create(ErrorCode::TooLarge, "hash-join field exceeds the VM value limit"));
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
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "value exceeds the VM value limit"));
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
Status Vm::Impl::RecordRelationRowSubtypesSlow(WindowRelationSubtypeState& st,
                                               std::span<const SqlValue> values) noexcept {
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
        return std::unexpected(
            Error::Create(ErrorCode::TooLarge, "value exceeds the VM value limit"));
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
            Error::Create(ErrorCode::TooLarge, "record text field exceeds the VM value limit"));
      }
      copied = SqlValueAccess::CopyText(target, text);
      break;
    }
    case SqlValueType::Blob: {
      const ByteView blob = VerifiedOpen(field.blob_value());
      if (blob.size() > limits_.maximum_value_bytes) {
        return std::unexpected(
            Error::Create(ErrorCode::TooLarge, "record blob field exceeds the VM value limit"));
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
    bool peeked = false;
    if (active_write_session_ != nullptr) [[likely]] {
      if (!write_cursors_.empty() && write_cursors_[0].fast_open &&
          program_->write_cursor(WriteCursorId{0}).database_index == 0U &&
          program_->write_cursor(WriteCursorId{0}).storage == WriteCursorStorageKind::RowIdTable &&
          program_->write_cursor(WriteCursorId{0}).root_page.value() == root_page.value())
          [[likely]] {
        peeked = active_write_session_->TryPeekTableRowFast(
            write_cursors_[0].fast_root, key_int, leaf_hint, found_out, local_payload, &new_hint);
      } else {
        peeked = active_write_session_->TryPeekTableRowFast(root_page, key_int, leaf_hint,
                                                            found_out, local_payload, &new_hint);
      }
    } else {
      peeked = writer_->TryPeekTableRowFast(root_page, key_int, leaf_hint, found_out, local_payload,
                                            &new_hint);
    }
    if (!peeked) {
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
    return std::unexpected(Error::Create(ErrorCode::Misuse, "table write cursor is not open"));
  }
  const WriteCursorDescriptor& desc = program_->write_cursor(cursor_id);
  TransactionWriter* const target_writer = WriterFor(desc.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "write cursor requires a transaction writer"));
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
        Error::Create(ErrorCode::Internal, "table write cursor failed to materialize"));
  }
  return &*runtime.table;
}

Result<IndexBtreeWriter*> Vm::Impl::RequireIndexWriter(WriteCursorId cursor_id) {
  RuntimeWriteCursor& runtime = WriteCursor(cursor_id);
  if (runtime.index.has_value()) {
    return &*runtime.index;
  }
  if (!runtime.fast_open) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "index write cursor is not open"));
  }
  const WriteCursorDescriptor& desc = program_->write_cursor(cursor_id);
  TransactionWriter* const target_writer = WriterFor(desc.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "write cursor requires a transaction writer"));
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
        Error::Create(ErrorCode::Internal, "index write cursor failed to materialize"));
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
  fast_row_epoch_ = (fast_row_epoch_ + 2U) | 1U;
  auto opened = OpenReadCursorMaterialized(cursor_id);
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
  if (runtime.row_state == RuntimeCursor::RowState::VirtualNull || runtime.peek_single_row_active) {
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
  if (runtime.has_fast_local_row && runtime.fast_row_counter == fast_row_epoch_) [[likely]] {
    return std::pair{runtime.row_bytes, ByteCount{runtime.row_bytes.size()}};
  }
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
          Error::Create(ErrorCode::TooLarge, "shared column length exceeds the size limit"));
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
    return std::unexpected(
        Error::Create(ErrorCode::TooLarge, "record field exceeds the VM value limit"));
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

}  // namespace modern_sqlite
