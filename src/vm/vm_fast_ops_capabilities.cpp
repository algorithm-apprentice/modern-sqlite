#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <variant>

#include "../runtime/sql_value_access.hpp"
#include "vm_fast_ops.hpp"
#include "vm_internal.hpp"

namespace modern_sqlite {
namespace {
using vm_detail::DispatchResult;
using vm_detail::FastOp;
using vm_detail::RuntimeAggregate;
using vm_detail::RuntimeCursor;
using vm_detail::ValueByteSize;
using vm_detail::VerifiedOpen;
}  // namespace

Status Vm::Impl::ExecFastInsertTopN(const FastOp& op) {
  return InsertTopNValues(TopNId{op.a}, std::span<const SqlValue>{registers_.data() + op.b, op.c});
}

Result<bool> Vm::Impl::ExecFastCheckTopN(const FastOp& op) {
  BoundedTopN& runtime = VerifiedOpen(top_ns_[op.a]);
  const SqlValue* const regs = registers_.data();
  const SqlValue& k0 = regs[op.b];
  const auto exceeds_threshold = [](auto v, const auto& thresh) noexcept {
    return thresh.descending
               ? (v < thresh.worst_key || (!thresh.multi_key && v == thresh.worst_key))
               : (v > thresh.worst_key || (!thresh.multi_key && v == thresh.worst_key));
  };
  if (k0.type() == SqlValueType::Integer) {
    if (const auto thresh = runtime.TryGetInt64RejectThreshold();
        thresh.has_value() && exceeds_threshold(SqlValueAccess::Integer(k0), *thresh)) [[likely]] {
      return true;
    }
  } else if (k0.type() == SqlValueType::Real) {
    if (const auto thresh = runtime.TryGetRealRejectThreshold();
        thresh.has_value() && exceeds_threshold(SqlValueAccess::Real(k0), *thresh)) [[likely]] {
      return true;
    }
  }
  const std::span<const SqlValue> key{regs + op.b, op.c};
  auto checked = runtime.CheckCandidateValues(key);
  if (!checked.has_value()) {
    return std::unexpected(std::move(checked.error()));
  }
  return *checked == TopNCheckResult::Rejected;
}

Status Vm::Impl::ExecFastInsertRelation(const FastOp& op, bool& duplicate_out) {
  duplicate_out = false;
  EphemeralRelation& runtime = Relation(RelationId{op.a});
  const std::span<const SqlValue> values{registers_.data() + op.b, op.c};
  InvalidateRelationBorrower(RelationId{op.a});
  if ((op.flags & vm_detail::kFastOpFlagRelMaterialized) != 0U) {
    auto appended = runtime.AppendRow(values);
    if (!appended.has_value()) {
      return appended;
    }
    return RecordRelationRowSubtypes(RelationId{op.a}, values);
  }
  if ((op.flags & vm_detail::kFastOpFlagRelQueue) != 0U) {
    return runtime.EnqueueRow(values);
  }
  const EphemeralInsertMode mode = (op.flags & vm_detail::kFastOpFlagRelReplace) != 0U
                                       ? EphemeralInsertMode::ReplaceExisting
                                       : EphemeralInsertMode::KeepExisting;
  auto inserted = runtime.InsertValues(values, mode);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  duplicate_out = (*inserted != EphemeralInsertResult::Inserted);
  return {};
}

// Returns 0 = jump to op.d (missing), 1 = jump to op.c (found), 2 = jump to orig null_target.
Result<std::uint8_t> Vm::Impl::ExecFastProbeRelationMembership(const FastOp& op) {
  EphemeralRelation& relation = Relation(RelationId{op.a});
  const SqlValue& key = registers_[op.b];
  if (key.type() == SqlValueType::Null) {
    if (relation.record_count() == 0U ||
        (op.flags & vm_detail::kFastOpFlagProbeRelSameNull) != 0U) {
      return std::uint8_t{0U};
    }
    return std::uint8_t{2U};
  }
  auto contained = relation.Contains(std::span<const SqlValue>{&key, 1U});
  if (!contained.has_value()) {
    return std::unexpected(std::move(contained.error()));
  }
  if (*contained) {
    return std::uint8_t{1U};
  }
  if ((op.flags & vm_detail::kFastOpFlagProbeRelSameNull) != 0U) {
    return std::uint8_t{0U};
  }
  auto has_null = relation.HasNullKey();
  if (!has_null.has_value()) {
    return std::unexpected(std::move(has_null.error()));
  }
  return *has_null ? std::uint8_t{2U} : std::uint8_t{0U};
}

bool Vm::Impl::ExecFastRewindRelation(const FastOp& op, bool& jumped_out) noexcept {
  jumped_out = false;
  RuntimeCursor& rt = cursors_[op.a];
  EphemeralRelation& erel = Relation(RelationId{op.c});
  const bool no_subtypes =
      op.c >= relation_subtypes_.size() || relation_subtypes_[op.c].subtypes.empty();
  bool has_row = false;
  const SqlValue* flat_row = nullptr;
  std::size_t flat_cols = 0U;
  if (erel.TryFirstMaterializedFlatRow(has_row, flat_row, flat_cols)) {
    rt.ClearRecordCache();
    if (!has_row) {
      jumped_out = true;
    } else if (no_subtypes) {
      rt.fast_flat_row = flat_row;
      rt.fast_flat_cols = static_cast<std::uint32_t>(flat_cols);
      rt.fast_row_counter = fast_row_epoch_;
    }
    return true;
  }
  ByteView local{};
  if (erel.TryFirstMaterializedInMemory(has_row, local)) {
    rt.ClearRecordCache();
    if (!has_row) {
      jumped_out = true;
    } else if (no_subtypes) {
      rt.row_bytes = local;
      rt.fast_row_counter = fast_row_epoch_;
      rt.has_fast_local_row = true;
    }
    return true;
  }
  return false;
}

bool Vm::Impl::ExecFastColdRelationOp(const FastOp& op, std::uint64_t step_count,
                                      bool& jumped_out) {
  jumped_out = false;
  SqlValue* const regs = registers_.data();
  switch (op.op) {
    case vm_detail::FastOpCode::DeleteRelation: {
      auto erased = Relation(RelationId{op.a}).EraseValues({regs + op.b, op.c});
      if (!erased.has_value()) {
        return FailFastStep(op.orig_pc, std::move(erased.error()), step_count);
      }
      if ((op.flags & vm_detail::kFastOpFlagRelPure) == 0U) {
        InvalidateFastRowEpochAndRefresh();
      }
      return true;
    }
    case vm_detail::FastOpCode::PopRelation: {
      auto popped = Relation(RelationId{op.a}).PopFirst(std::span<SqlValue>{regs + op.b, op.c});
      if (!popped.has_value()) {
        return FailFastStep(op.orig_pc, std::move(popped.error()), step_count);
      }
      jumped_out = !*popped;
      return true;
    }
    case vm_detail::FastOpCode::ContainsRelation: {
      auto contained = Relation(RelationId{op.a}).ContainsValues({regs + op.b, op.c});
      if (!contained.has_value()) {
        return FailFastStep(op.orig_pc, std::move(contained.error()), step_count);
      }
      if ((op.flags & vm_detail::kFastOpFlagRelPure) == 0U) {
        InvalidateFastRowEpochAndRefresh();
      }
      jumped_out = *contained;
      return true;
    }
    case vm_detail::FastOpCode::CheckRelationMembership: {
      DispatchResult res =
          Execute(op.orig_pc, OpenRelationInstruction{.relation = RelationId{op.a}});
      if (!res.has_value()) {
        return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
      }
      InvalidateFastRowEpochAndRefresh();
      return true;
    }
    default:
      return false;
  }
}

bool Vm::Impl::ExecFastInsertSorterSlow(const FastOp& op, std::uint64_t step_count,
                                        RecordSorter& runtime, std::span<const SqlValue> values) {
  Status inserted = runtime.Insert(values);
  if (!inserted.has_value()) {
    return FailFastStep(op.orig_pc, std::move(inserted.error()), step_count);
  }
  return true;
}

bool Vm::Impl::ExecFastAggregateControl(const FastOp& op, std::uint64_t step_count) {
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
      return FailFastStep(op.orig_pc, std::move(res.error()), step_count);
    }
    if (overflowed) {
      deferred_sum_overflow_ = true;
    }
    MODERN_SQLITE_RECORD_AGGREGATE_OPERATION(instrumentation::AggregateWorkMetric::Finalize);
    if (res->type() == SqlValueType::Integer && res->subtype() == 0U) [[likely]] {
      SqlValueAccess::SetInteger(registers_[op.c], SqlValueAccess::Integer(*res));
    } else if (auto st = SetRegister(RegisterId{op.c}, std::move(*res)); !st.has_value()) {
      return FailFastStep(op.orig_pc, std::move(st.error()), step_count);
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

bool Vm::Impl::ExecFastStepHashGroupSlow(const FastOp& op, std::uint64_t step_count,
                                         const vm_detail::RuntimeHashGroup::FastMissHint* miss) {
  vm_detail::RuntimeHashGroup& rt = VerifiedOpen(hash_groups_[op.a]);
  const std::span<const SqlValue> vals =
      op.c == 0U ? std::span<const SqlValue>{}
                 : std::span<const SqlValue>{registers_.data() + op.b, op.c};
  Status stepped = rt.Step(vals, [this]() { return EnsureStatementTemporaryStorage(); }, miss);
  if (!stepped.has_value()) {
    return FailFastStep(op.orig_pc, std::move(stepped.error()), step_count);
  }
  if ((op.flags & vm_detail::kFastOpFlagHashGroupPure) == 0U) {
    InvalidateFastRowEpochAndRefresh();
  }
  return true;
}

Status Vm::Impl::ExecFastReadHashJoinField(const FastOp& op) {
  SqlValue* const regs = registers_.data();
  const vm_detail::RuntimeHashJoin& rt = VerifiedOpen(hash_joins_[op.a]);
  const SqlValue* val = rt.TryCurrentFieldFast(op.b);
  if (val == nullptr) {
    SqlValueAccess::SetNull(regs[op.c]);
    return {};
  }
  const SqlValueType vt = val->type();
  if (vt == SqlValueType::Integer) {
    if ((op.flags & vm_detail::kFastOpFlagReadFieldRealAffinity) != 0U) {
      SqlValueAccess::SetReal(regs[op.c], static_cast<double>(SqlValueAccess::Integer(*val)));
    } else {
      SqlValueAccess::SetInteger(regs[op.c], SqlValueAccess::Integer(*val));
      regs[op.c].set_subtype(val->subtype());
    }
    return {};
  }
  if (vt == SqlValueType::Real) {
    SqlValueAccess::SetReal(regs[op.c], SqlValueAccess::Real(*val));
    regs[op.c].set_subtype(val->subtype());
    return {};
  }
  if (vt == SqlValueType::Null && !val->has_pointer()) {
    SqlValueAccess::SetNull(regs[op.c]);
    regs[op.c].set_subtype(val->subtype());
    return {};
  }
  if (ValueByteSize(*val) > limits_.maximum_value_bytes) {
    return std::unexpected(
        Error::Create(ErrorCode::TooLarge, "hash-join field exceeds the VM value limit"));
  }
  if ((op.flags & vm_detail::kFastOpFlagReadFieldBorrow) != 0U && val->subtype() == 0U) {
    if (vt == SqlValueType::Text) {
      SqlValueAccess::BorrowEphemeralText(regs[op.c], SqlValueAccess::Text(*val).bytes());
      return {};
    }
    if (vt == SqlValueType::Blob) {
      SqlValueAccess::BorrowEphemeralBlob(regs[op.c], SqlValueAccess::Blob(*val));
      return {};
    }
  }
  return SqlValueAccess::Copy(regs[op.c], *val);
}

bool Vm::Impl::ExecFastBuildHashJoin(const FastOp& op, std::uint64_t step_count) {
  vm_detail::RuntimeHashJoin& rt = VerifiedOpen(hash_joins_[op.a]);
  const std::span<const SqlValue> vals =
      op.c == 0U ? std::span<const SqlValue>{}
                 : std::span<const SqlValue>{registers_.data() + op.b, op.c};
  const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
  const bool check_ov = hash_join_configs_[op.a].check_deferred_overflow;
  const bool row_ov = check_ov && deferred_sum_overflow_;
  if (check_ov) {
    deferred_sum_overflow_ = false;
  }
  auto built = rt.Build(vals, [this]() { return EnsureStatementTemporaryStorage(); }, row_ov);
  if (!built.has_value()) {
    return FailFastStep(op.orig_pc, std::move(built.error()), step_count);
  }
  if (!pure_hj) {
    InvalidateFastRowEpochAndRefresh();
  }
  return true;
}

bool Vm::Impl::ExecFastProbeHashJoinSlow(const FastOp& op, std::uint64_t step_count,
                                         bool& matched_out) {
  vm_detail::RuntimeHashJoin& rt = VerifiedOpen(hash_joins_[op.a]);
  const std::span<const SqlValue> keys =
      op.c == 0U ? std::span<const SqlValue>{}
                 : std::span<const SqlValue>{registers_.data() + op.b, op.c};
  const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
  auto probed = rt.Probe(keys);
  if (!probed.has_value()) {
    return FailFastStep(op.orig_pc, std::move(probed.error()), step_count);
  }
  if (!pure_hj) {
    InvalidateFastRowEpochAndRefresh();
  }
  if (*probed && rt.current_row_overflowed()) [[unlikely]] {
    return FailFastStep(op.orig_pc, Error::Create(ErrorCode::Generic, "integer overflow"),
                        step_count);
  }
  matched_out = *probed;
  return true;
}

bool Vm::Impl::ExecFastNextHashJoinSlow(const FastOp& op, std::uint64_t step_count,
                                        bool& matched_out) {
  vm_detail::RuntimeHashJoin& rt = VerifiedOpen(hash_joins_[op.a]);
  const bool pure_hj = (op.flags & vm_detail::kFastOpFlagHashJoinPure) != 0U;
  auto advanced = rt.Next();
  if (!advanced.has_value()) {
    return FailFastStep(op.orig_pc, std::move(advanced.error()), step_count);
  }
  if (!pure_hj) {
    InvalidateFastRowEpochAndRefresh();
  }
  matched_out = *advanced;
  return true;
}

bool Vm::Impl::FinishFastTableMutation(const FastOp& op, std::uint64_t step_count,
                                       const FastTableMutationFinish& info) {
  ++column_write_counter_;
  if (info.publish_change) {
    if (change_count_ == std::numeric_limits<std::uint64_t>::max()) {
      return FailStepCode(op.orig_pc + 1U, ErrorCode::TooLarge, step_count,
                          "VM change count is exhausted");
    }
    ++change_count_;
  }
  if (info.last_insert_rowid.has_value()) {
    last_insert_rowid_event_ = info.last_insert_rowid;
  }
  if (info.update_hook_op != 0) {
    NotifyUpdateHook(info.update_hook_op, info.hook_rowid);
    RefreshActiveWriteSession();
  }
  BumpFastRowEpoch();
  if (!cursors_.empty()) {
    SyncExternalCursorInvalidation();
  }
  return true;
}

namespace {
template <typename WriterPtr, typename SessionFn, typename WriterFn, typename TableFn>
[[nodiscard]] inline bool TryDispatchFastTableWrite(vm_detail::RuntimeWriteCursor& rt,
                                                    BtreeWriteSession* session, WriterPtr writer,
                                                    PageNumber root_page, SessionFn&& on_session,
                                                    WriterFn&& on_writer,
                                                    TableFn&& on_table) noexcept {
  if (rt.fast_open && session != nullptr) [[likely]] {
    return on_session(*session, rt.fast_root);
  }
  if (rt.fast_open && writer != nullptr) {
    return on_writer(*writer, root_page);
  }
  if (rt.table.has_value()) {
    return on_table(*rt.table);
  }
  return false;
}
}  // namespace

Vm::Impl::FastHandledOutcome Vm::Impl::ExecFastTryWriteOp(const FastOp& op,
                                                          std::uint64_t step_count) {
  const auto fail_code = [&](ErrorCode code, const char* msg) -> FastHandledOutcome {
    (void)FailStepCode(op.orig_pc + 1U, code, step_count, msg);
    return FastHandledOutcome::Failed;
  };
  const SqlValue* const regs = registers_.data();
  const WriteCursorDescriptor* const write_descs = program_->write_cursors().data();
  vm_detail::RuntimeWriteCursor* const wcurs = write_cursors_.data();
  switch (op.op) {
    case vm_detail::FastOpCode::CheckInsertRowId: {
      const SqlValue& rid = regs[op.b];
      if (rid.type() != SqlValueType::Integer) {
        return FastHandledOutcome::NeedFallback;
      }
      const std::int64_t rid_val = SqlValueAccess::Integer(rid);
      const PageNumber root_page(write_descs[op.a].root_page.value());
      bool found_fast = false;
      const bool checked = TryDispatchFastTableWrite(
          wcurs[op.a], active_write_session_, writer_, root_page,
          [&](auto& s, auto root) noexcept {
            return s.TryContainsTableRowIdFast(root, rid_val, found_fast);
          },
          [&](auto& w, PageNumber root) noexcept {
            return w.TryContainsTableRowIdFast(root, rid_val, found_fast);
          },
          [&](auto& t) noexcept { return t.TryContainsRowIdFast(rid_val, found_fast); });
      if (!checked) {
        return FastHandledOutcome::NeedFallback;
      }
      return found_fast ? fail_code(ErrorCode::Constraint, "UNIQUE constraint failed")
                        : FastHandledOutcome::Handled;
    }
    case vm_detail::FastOpCode::InsertTable: {
      const SqlValue& rid_reg = regs[op.b];
      const SqlValue& rec_reg = regs[op.c];
      if (rid_reg.type() != SqlValueType::Integer || rec_reg.type() != SqlValueType::Blob) {
        return FastHandledOutcome::NeedFallback;
      }
      const std::int64_t rid_val = SqlValueAccess::Integer(rid_reg);
      const ByteView rec_val = SqlValueAccess::Blob(rec_reg);
      const WriteCursorDescriptor& desc = write_descs[op.a];
      const bool inserted_fast = TryDispatchFastTableWrite(
          wcurs[op.a], active_write_session_, writer_, PageNumber(desc.root_page.value()),
          [&](auto& s, auto root) noexcept {
            return s.TryInsertTableRightmostFast(root, rid_val, rec_val);
          },
          [&](auto& w, PageNumber root) noexcept {
            return w.TryInsertTableRightmostFast(root, rid_val, rec_val);
          },
          [&](auto& t) noexcept { return t.TryInsertRightmostFast(rid_val, rec_val); });
      if (!inserted_fast) {
        return FastHandledOutcome::NeedFallback;
      }
      const auto& mut_res = program_->mutation_result();
      const FastTableMutationFinish fin{
          .publish_change = mut_res.publishes_changes,
          .last_insert_rowid = mut_res.publishes_last_insert_rowid
                                   ? std::optional<std::int64_t>{rid_val}
                                   : std::nullopt,
          .update_hook_op = desc.emits_update_hook ? 18 : 0,
          .hook_rowid = rid_val,
      };
      return FinishFastTableMutation(op, step_count, fin) ? FastHandledOutcome::Handled
                                                          : FastHandledOutcome::Failed;
    }
    case vm_detail::FastOpCode::UpdateTable: {
      const SqlValue& old_reg = regs[op.b];
      const SqlValue& new_reg = regs[op.d];
      const SqlValue& rec_reg = regs[op.c];
      if (old_reg.type() != SqlValueType::Integer || new_reg.type() != SqlValueType::Integer ||
          rec_reg.type() != SqlValueType::Blob) {
        return FastHandledOutcome::NeedFallback;
      }
      const std::int64_t old_id = SqlValueAccess::Integer(old_reg);
      if (SqlValueAccess::Integer(new_reg) != old_id) {
        return FastHandledOutcome::NeedFallback;
      }
      const WriteCursorDescriptor& desc = write_descs[op.a];
      const PageNumber root_page(desc.root_page.value());
      const std::optional<TableLeafHint> leaf_hint =
          desc.database_index == 0U ? TryMatchTableLeafHint(root_page, old_id) : std::nullopt;
      const ByteView rec_val = SqlValueAccess::Blob(rec_reg);
      const bool ok = TryDispatchFastTableWrite(
          wcurs[op.a], active_write_session_, writer_, root_page,
          [&](auto& s, auto root) noexcept {
            return s.TryUpdateTableInPlaceFast(root, old_id, rec_val, leaf_hint);
          },
          [&](auto& w, PageNumber root) noexcept {
            return w.TryUpdateTableInPlaceFast(root, old_id, rec_val, leaf_hint);
          },
          [&](auto& t) noexcept {
            return t.TryUpdateExistingInPlaceFast(old_id, rec_val, leaf_hint);
          });
      if (!ok) {
        return FastHandledOutcome::NeedFallback;
      }
      const FastTableMutationFinish fin{
          .publish_change = true,
          .update_hook_op = desc.emits_update_hook ? 23 : 0,
          .hook_rowid = old_id,
      };
      return FinishFastTableMutation(op, step_count, fin) ? FastHandledOutcome::Handled
                                                          : FastHandledOutcome::Failed;
    }
    case vm_detail::FastOpCode::UpdateCurrentTable: {
      RuntimeCursor& rt = cursors_[op.a];
      const SqlValue& rec_reg = regs[op.b];
      if (rec_reg.type() == SqlValueType::Blob &&
          (update_hook_ == nullptr || update_hook_->callback == nullptr)) {
        if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage);
            mut != nullptr && mut->TryReplaceCurrentFast(SqlValueAccess::Blob(rec_reg))) {
          rt.ClearRecordCache();
          return FinishFastTableMutation(op, step_count, FastTableMutationFinish{})
                     ? FastHandledOutcome::Handled
                     : FastHandledOutcome::Failed;
        }
      }
      return FastHandledOutcome::NeedFallback;
    }
    case vm_detail::FastOpCode::DeleteTable: {
      const SqlValue& rid_reg = regs[op.b];
      if (rid_reg.type() != SqlValueType::Integer) {
        return FastHandledOutcome::NeedFallback;
      }
      const WriteCursorDescriptor& desc = write_descs[op.a];
      const PageNumber root_page(desc.root_page.value());
      const std::int64_t rid = SqlValueAccess::Integer(rid_reg);
      const std::optional<TableLeafHint> leaf_hint =
          desc.database_index == 0U ? TryMatchTableLeafHint(root_page, rid) : std::nullopt;
      bool deleted = false;
      const bool ok = TryDispatchFastTableWrite(
          wcurs[op.a], active_write_session_, writer_, root_page,
          [&](auto& s, auto root) noexcept {
            return s.TryDeleteTableFast(root, rid, deleted, leaf_hint);
          },
          [&](auto& w, PageNumber root) noexcept {
            return w.TryDeleteTableFast(root, rid, deleted, leaf_hint);
          },
          [&](auto& t) noexcept { return t.TryDeleteFast(rid, deleted, leaf_hint); });
      if (!ok) {
        return FastHandledOutcome::NeedFallback;
      }
      if (deleted) {
        const FastTableMutationFinish fin{
            .publish_change = true,
            .update_hook_op = desc.emits_update_hook ? 9 : 0,
            .hook_rowid = rid,
        };
        if (!FinishFastTableMutation(op, step_count, fin)) {
          return FastHandledOutcome::Failed;
        }
      }
      return FastHandledOutcome::Handled;
    }
    default:
      return FastHandledOutcome::NeedFallback;
  }
}

bool Vm::Impl::ExecFastWriteFallback(const FastOp& op, std::uint64_t step_count) {
  program_counter_ = op.orig_pc + 1U;
  DispatchResult fb = Dispatch(op.orig_pc, program_->instructions()[op.orig_pc]);
  RefreshActiveWriteSession();
  if (!fb.has_value()) {
    return FailFastStep(op.orig_pc, std::move(fb.error()), step_count);
  }
  BumpFastRowEpoch();
  SyncExternalCursorInvalidation();
  return true;
}

Vm::Impl::FastJumpWriteOutcome Vm::Impl::ExecFastJumpWriteAndFallback(const FastOp& op,
                                                                      std::uint64_t step_count) {
  if (op.op == vm_detail::FastOpCode::CheckRowIdExists) {
    const SqlValue& rid_reg = registers_.data()[op.b];
    if (rid_reg.type() == SqlValueType::Integer) [[likely]] {
      const std::int64_t rid = SqlValueAccess::Integer(rid_reg);
      const WriteCursorDescriptor& desc = program_->write_cursors().data()[op.a];
      const PageNumber root_page(desc.root_page.value());
      bool found = false;
      TableLeafHint found_hint{};
      const bool ok = TryDispatchFastTableWrite(
          write_cursors_.data()[op.a], active_write_session_, writer_, root_page,
          [&](auto& s, auto root) noexcept {
            return s.TryContainsTableRowIdFast(root, rid, found, &found_hint);
          },
          [&](auto& w, PageNumber root) noexcept {
            return w.TryContainsTableRowIdFast(root, rid, found, &found_hint);
          },
          [&](auto& t) noexcept { return t.TryContainsRowIdFast(rid, found, &found_hint); });
      if (ok) [[likely]] {
        if (!found) {
          return FastJumpWriteOutcome::Jumped;
        }
        if (desc.database_index == 0U) {
          RecordTableLeafHint(root_page, found_hint, rid);
        }
        return FastJumpWriteOutcome::Continued;
      }
    }
  } else {
    RuntimeCursor& rt = cursors_[op.a];
    if (update_hook_ == nullptr || update_hook_->callback == nullptr) {
      if (auto* mut = std::get_if<TableBtreeMutationCursor>(&rt.storage); mut != nullptr) {
        bool has_next = false;
        if (mut->TryDeleteAndNextFast(has_next)) {
          rt.ClearRecordCache();
          if (!FinishFastTableMutation(op, step_count, FastTableMutationFinish{})) {
            return FastJumpWriteOutcome::Failed;
          }
          return has_next ? FastJumpWriteOutcome::Continued : FastJumpWriteOutcome::Jumped;
        }
      }
    }
  }
  program_counter_ = op.orig_pc + 1U;
  DispatchResult fb = Dispatch(op.orig_pc, program_->instructions()[op.orig_pc]);
  RefreshActiveWriteSession();
  if (!fb.has_value()) {
    (void)FailFastStep(op.orig_pc, std::move(fb.error()), step_count);
    return FastJumpWriteOutcome::Failed;
  }
  BumpFastRowEpoch();
  SyncExternalCursorInvalidation();
  return FastJumpWriteOutcome::ReloadPc;
}

}  // namespace modern_sqlite
