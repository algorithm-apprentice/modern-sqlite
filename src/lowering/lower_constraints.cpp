#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {
namespace {

template <typename T>
struct ScopedRestore {
  T& slot;
  T previous;
  ~ScopedRestore() { slot = std::move(previous); }
};

}  // namespace

ConflictAction PlanLowerer::EffectiveConflictAction(ConflictAction statement_conflict,
                                                    ConflictAction constraint_conflict) noexcept {
  if (statement_conflict != ConflictAction::Default) {
    return statement_conflict;
  }
  if (constraint_conflict != ConflictAction::Default) {
    return constraint_conflict;
  }
  return ConflictAction::Abort;
}

bool PlanLowerer::HasAnyReplaceConflict(const BoundMutationTarget& target,
                                        ConflictAction statement_conflict,
                                        bool check_rowid) noexcept {
  if (check_rowid &&
      EffectiveConflictAction(statement_conflict, target.rowid_primary_key_conflict) ==
          ConflictAction::Replace) {
    return true;
  }
  for (const BoundIndexMaintenance& index : target.indexes) {
    if (index.unique && EffectiveConflictAction(statement_conflict, index.conflict_action) ==
                            ConflictAction::Replace) {
      return true;
    }
  }
  return false;
}

LoweringResult<bool> PlanLowerer::HasUpdateReplaceConflict(const BoundMutationTarget& target,
                                                           const BoundUpdate& update) {
  const ConflictAction stmt_conflict = update.conflict_action();
  if (update.changes_rowid() &&
      EffectiveConflictAction(stmt_conflict, target.rowid_primary_key_conflict) ==
          ConflictAction::Replace) {
    return true;
  }
  for (const BoundIndexMaintenance& index : target.indexes) {
    if (!index.unique ||
        EffectiveConflictAction(stmt_conflict, index.conflict_action) != ConflictAction::Replace) {
      continue;
    }
    auto affected = UpdateAffectsIndex(update, index);
    if (!affected.has_value()) {
      return std::unexpected(affected.error());
    }
    if (*affected) {
      return true;
    }
  }
  return false;
}

bool PlanLowerer::NeedsExplicitNotNullChecks(const BoundMutationTarget& target,
                                             ConflictAction statement_conflict,
                                             bool is_update) const noexcept {
  bool has_active_not_null = false;
  for (const BoundMutationColumn& column : target.columns) {
    if (column.rowid_alias || !column.not_null) {
      continue;
    }
    if (is_update && column.generated_kind == GeneratedColumnKind::None &&
        !IsUpdateColumnEffective(column.column)) {
      continue;
    }
    has_active_not_null = true;
    if (EffectiveConflictAction(statement_conflict, column.not_null_conflict) !=
        ConflictAction::Abort) {
      return true;
    }
  }
  if (!has_active_not_null) {
    return false;
  }
  if (!is_update && bound_insert_ != nullptr && !bound_insert_->upserts().empty()) {
    return true;
  }
  if (target.has_virtual_columns || !target.generated_columns.empty() ||
      !target.check_constraints.empty()) {
    return true;
  }
  // If any uniqueness check has a non-ABORT conflict action (e.g. IGNORE/ROLLBACK/FAIL/REPLACE),
  // NOT NULL must run explicitly before uniqueness checks so NOT NULL precedence matches SQLite.
  const bool check_rowid = !is_update || ActiveUpdateChangesRowId();
  if (check_rowid &&
      EffectiveConflictAction(statement_conflict, target.rowid_primary_key_conflict) !=
          ConflictAction::Abort) {
    return true;
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (!index_cursor.updated_by_statement) {
      continue;
    }
    const BoundIndexMaintenance& index = target.indexes[index_cursor.target_index];
    if (index.unique && EffectiveConflictAction(statement_conflict, index.conflict_action) !=
                            ConflictAction::Abort) {
      return true;
    }
  }
  return false;
}

std::span<const BoundUpdateAssignment> PlanLowerer::ActiveUpdateAssignments() const noexcept {
  if (mut_->active_upsert_clause != nullptr) {
    return mut_->active_upsert_clause->assignments;
  }
  return bound_update_ != nullptr ? bound_update_->assignments()
                                  : std::span<const BoundUpdateAssignment>{};
}

bool PlanLowerer::ActiveUpdateChangesRowId() const noexcept {
  if (mut_->active_upsert_clause != nullptr) {
    return mut_->active_upsert_clause->changes_rowid;
  }
  return bound_update_ != nullptr && bound_update_->changes_rowid();
}

bool PlanLowerer::IsUpdateColumnEffective(ColumnId column) const noexcept {
  return std::ranges::any_of(ActiveUpdateAssignments(),
                             [column](const BoundUpdateAssignment& assignment) {
                               return assignment.effective && assignment.target.column == column;
                             });
}

bool PlanLowerer::TargetNeedsDynamicConflictDelete(const BoundMutationTarget& target) noexcept {
  for (const BoundIndexMaintenance& index : target.indexes) {
    for (const BoundIndexTerm& term : index.terms) {
      if (term.expression.has_value()) {
        return true;
      }
      if (term.column.has_value()) {
        const std::optional<std::uint32_t> col_index = TargetColumnIndex(target, *term.column);
        if (col_index.has_value() &&
            target.columns[*col_index].generated_kind == GeneratedColumnKind::Virtual) {
          return true;
        }
      }
    }
  }
  return false;
}

LoweringResult<void> PlanLowerer::AddConflictDeleteDescriptor(const BoundMutationTarget& target) {
  if (!mut_->write_cursor.has_value()) {
    return std::unexpected(InternalFailure("conflict delete requires table write cursor"));
  }
  if (TargetNeedsDynamicConflictDelete(target)) {
    const CatalogSnapshot* catalog =
        bound_insert_ != nullptr ? bound_insert_->catalog()
                                 : (bound_update_ != nullptr ? bound_update_->catalog() : nullptr);
    if (catalog == nullptr || target.table.value >= catalog->tables().size()) {
      return std::unexpected(
          InternalFailure("dynamic conflict delete requires catalog table metadata"));
    }
    const CatalogTable& table = catalog->table(target.table);
    ReadCursorDescriptor read_desc{
        .root_page = RootPageNumber(target.root_page.value),
        .storage = CursorStorageKind::RowIdTable,
        .record_field_count = table.stored_column_count,
        .fields = {},
        .index_columns = {},
        .database_index = table.database_index,
    };
    read_desc.fields.reserve(target.columns.size());
    for (const BoundMutationColumn& col : target.columns) {
      auto field = CatalogFieldSource(table, col.column);
      if (!field.has_value()) {
        return std::unexpected(field.error());
      }
      read_desc.fields.push_back(*field);
    }
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(read_desc)),
                                       "unable to add conflict read cursor descriptor");
    if (!cursor.has_value()) {
      return std::unexpected(cursor.error());
    }
    mut_->conflict_read_cursor = *cursor;
    ConflictDeleteDescriptor table_only{
        .table_cursor = AssumeValue(mut_->write_cursor),
    };
    table_only.missing_column_constants.assign(target.columns.size(), std::nullopt);
    auto added =
        ConvertProgramResult(AssumeValue(builder_).AddConflictDelete(std::move(table_only)),
                             "unable to add table-only conflict delete descriptor");
    if (!added.has_value()) {
      return std::unexpected(added.error());
    }
    mut_->conflict_delete_id = *added;
    return {};
  }
  ConflictDeleteDescriptor desc{
      .table_cursor = AssumeValue(mut_->write_cursor),
  };
  desc.missing_column_constants.reserve(target.columns.size());
  for (const BoundMutationColumn& column : target.columns) {
    if (!column.rowid_alias && column.missing_record_value != nullptr) {
      auto constant = AddConstant(column.missing_record_value->Clone());
      if (!constant.has_value()) {
        return std::unexpected(constant.error());
      }
      desc.missing_column_constants.emplace_back(*constant);
    } else {
      desc.missing_column_constants.emplace_back(std::nullopt);
    }
  }
  desc.indexes.reserve(mut_->index_write_cursors.size());
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    const BoundIndexMaintenance& index = target.indexes[index_cursor.target_index];
    ConflictDeleteIndexEntry entry{
        .index_cursor = index_cursor.cursor,
        .partial = index.partial_predicate.has_value(),
    };
    entry.term_columns.reserve(index.terms.size());
    for (const BoundIndexTerm& term : index.terms) {
      if (term.column.has_value()) {
        const std::optional<std::uint32_t> col_index = TargetColumnIndex(target, *term.column);
        if (!col_index.has_value()) {
          return std::unexpected(
              InternalFailure("conflict delete index term references unknown column"));
        }
        if (target.columns[*col_index].generated_kind == GeneratedColumnKind::Virtual) {
          entry.has_virtual_column = true;
        }
        entry.term_columns.push_back(col_index);
      } else {
        entry.term_columns.emplace_back(std::nullopt);
      }
    }
    desc.indexes.push_back(std::move(entry));
  }
  auto added = ConvertProgramResult(AssumeValue(builder_).AddConflictDelete(std::move(desc)),
                                    "unable to add conflict delete descriptor");
  if (!added.has_value()) {
    return std::unexpected(added.error());
  }
  mut_->conflict_delete_id = *added;
  return {};
}

LoweringResult<void> PlanLowerer::AddAutoIncrementDescriptor(const BoundMutationTarget& target) {
  if (!target.autoincrement) {
    return {};
  }
  if (!target.sequence_root_page.has_value() || target.sequence_root_page->value == 0U) {
    return std::unexpected(InternalFailure("AUTOINCREMENT target has no sqlite_sequence root"));
  }
  WriteCursorDescriptor descriptor{
      .root_page = RootPageNumber(target.sequence_root_page->value),
      .columns =
          {
              WriteColumnDescriptor{.affinity = TypeAffinity::None},
              WriteColumnDescriptor{.affinity = TypeAffinity::None},
          },
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .pending_root = false,
      .storage = WriteCursorStorageKind::RowIdTable,
      .database_index = target.database_index,
  };
  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(descriptor)),
                                     "unable to add sqlite_sequence write cursor");
  if (!cursor.has_value()) {
    return std::unexpected(cursor.error());
  }
  mut_->sequence_write_cursor = *cursor;
  auto name_const = AddConstant(SqlValue::Text(Utf8View{target.table_name}));
  if (!name_const.has_value()) {
    return std::unexpected(name_const.error());
  }
  mut_->autoinc_table_name_constant = *name_const;
  return {};
}

LoweringResult<void> PlanLowerer::AddInsertSourceDescriptors() {
  if (bound_insert_ == nullptr || !bound_insert_->source_query().has_value()) {
    return {};
  }
  const std::size_t col_count = bound_insert_->target_fields().size();
  if (col_count == 0U || col_count >= kMaximumRecordFieldCount) {
    return std::unexpected(InternalFailure("INSERT SELECT source column count is invalid"));
  }
  auto binary = EnsureBinarySymbol();
  if (!binary.has_value()) {
    return std::unexpected(binary.error());
  }
  OrderingRecordDescriptor relation_desc{
      .field_count = static_cast<std::uint32_t>(col_count),
      .key_field_count = 1U,
      .key_columns = {OrderingColumnMetadata{.collation = *binary}},
      .relation_purpose = RelationPurpose::Materialized,
  };
  auto relation = ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(relation_desc)),
                                       "unable to add INSERT source relation descriptor");
  if (!relation.has_value()) {
    return std::unexpected(relation.error());
  }
  mut_->insert_source_relation = *relation;

  ReadCursorDescriptor cursor_desc{
      .root_page = RootPageNumber(0),
      .storage = CursorStorageKind::EphemeralTable,
      .record_field_count = static_cast<std::uint32_t>(col_count + 1U),
      .fields = {},
      .index_columns = {},
      .relation = *relation,
      .index_key_field_count = 0,
  };
  cursor_desc.fields.reserve(col_count);
  for (std::size_t idx = 0; idx < col_count; ++idx) {
    cursor_desc.fields.push_back(CursorFieldSource{
        .kind = CursorFieldSourceKind::RecordField,
        .record_field = static_cast<std::uint32_t>(idx + 1U),
    });
  }
  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(cursor_desc)),
                                     "unable to add INSERT source cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(cursor.error());
  }
  mut_->insert_source_cursor = *cursor;
  return {};
}

LoweringResult<Label> PlanLowerer::EnsureSkipRowLabel(std::optional<Label>& skip_row) {
  if (!skip_row.has_value()) {
    auto created = CreateLabel();
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    skip_row = *created;
  }
  return *skip_row;
}

LoweringResult<void> PlanLowerer::EmitConstraintFailure(ConflictAction action,
                                                        std::string_view message,
                                                        std::optional<Label>& skip_row) {
  if (action == ConflictAction::Ignore) {
    auto target = EnsureSkipRowLabel(skip_row);
    if (!target.has_value()) {
      return std::unexpected(target.error());
    }
    return EmitJump(*target);
  }
  BytecodeConflictAction bc_action = BytecodeConflictAction::Abort;
  if (action == ConflictAction::Rollback) {
    bc_action = BytecodeConflictAction::Rollback;
  } else if (action == ConflictAction::Fail) {
    bc_action = BytecodeConflictAction::Fail;
  }
  if (bc_action == BytecodeConflictAction::Abort) {
    auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                       "unable to mark constraint abort");
    if (!marked.has_value()) {
      return marked;
    }
  }
  auto msg_const = AddConstant(SqlValue::Text(Utf8View{message}));
  if (!msg_const.has_value()) {
    return std::unexpected(msg_const.error());
  }
  return Append(HaltConstraintInstruction{
      .action = bc_action,
      .message = *msg_const,
  });
}

LoweringResult<void> PlanLowerer::EmitNotNullChecks(const BoundMutationTarget& target,
                                                    ConflictAction statement_conflict,
                                                    RegisterId values_first, bool is_update,
                                                    std::optional<Label>& skip_row,
                                                    bool only_generated) {
  if (!NeedsExplicitNotNullChecks(target, statement_conflict, is_update)) {
    return {};
  }
  for (int pass = 0; pass < 2; ++pass) {
    bool saw_replace = false;
    for (std::size_t index = 0; index < target.columns.size(); ++index) {
      const BoundMutationColumn& column = target.columns[index];
      if (column.rowid_alias || !column.not_null) {
        continue;
      }
      const bool is_generated = column.generated_kind != GeneratedColumnKind::None;
      if (only_generated != is_generated) {
        continue;
      }
      if (is_update && !is_generated && !IsUpdateColumnEffective(column.column)) {
        continue;
      }
      ConflictAction action = EffectiveConflictAction(statement_conflict, column.not_null_conflict);
      if (action == ConflictAction::Replace) {
        if (pass == 1 || is_generated || !column.has_default) {
          action = ConflictAction::Abort;
        }
      } else if (pass == 1) {
        continue;
      }
      const RegisterId col_reg{values_first.value() + static_cast<std::uint32_t>(index)};
      if (action == ConflictAction::Replace) {
        auto ok = CreateLabel();
        if (!ok.has_value()) {
          return std::unexpected(ok.error());
        }
        auto jumped = ConvertProgramResult(
            AssumeValue(builder_).EmitJumpIf(col_reg, JumpCondition::IfNotNull, *ok),
            "unable to emit NOT NULL REPLACE jump");
        if (!jumped.has_value()) {
          return std::unexpected(jumped.error());
        }
        if (column.default_expression.has_value()) {
          if (auto emitted = EmitExpression(*column.default_expression, col_reg);
              !emitted.has_value()) {
            return emitted;
          }
        } else if (column.default_value != nullptr) {
          auto constant = AddConstant(column.default_value->Clone());
          if (!constant.has_value()) {
            return std::unexpected(constant.error());
          }
          if (auto loaded =
                  Append(LoadConstantInstruction{.constant = *constant, .output = col_reg});
              !loaded.has_value()) {
            return loaded;
          }
        } else {
          auto null_const = EnsureNullConstant();
          if (!null_const.has_value()) {
            return std::unexpected(null_const.error());
          }
          if (auto loaded =
                  Append(LoadConstantInstruction{.constant = *null_const, .output = col_reg});
              !loaded.has_value()) {
            return loaded;
          }
        }
        if (auto bound = BindLabel(*ok); !bound.has_value()) {
          return bound;
        }
        saw_replace = true;
      } else if (action == ConflictAction::Ignore) {
        auto target_label = EnsureSkipRowLabel(skip_row);
        if (!target_label.has_value()) {
          return std::unexpected(target_label.error());
        }
        auto jumped = ConvertProgramResult(
            AssumeValue(builder_).EmitJumpIf(col_reg, JumpCondition::IfNull, *target_label),
            "unable to emit NOT NULL IGNORE jump");
        if (!jumped.has_value()) {
          return std::unexpected(jumped.error());
        }
      } else {
        auto ok = CreateLabel();
        if (!ok.has_value()) {
          return std::unexpected(ok.error());
        }
        auto jumped = ConvertProgramResult(
            AssumeValue(builder_).EmitJumpIf(col_reg, JumpCondition::IfNotNull, *ok),
            "unable to emit NOT NULL check jump");
        if (!jumped.has_value()) {
          return std::unexpected(jumped.error());
        }
        std::string msg = "NOT NULL constraint failed: ";
        msg.append(target.table_name);
        msg.push_back('.');
        msg.append(column.name);
        if (auto failed = EmitConstraintFailure(action, msg, skip_row); !failed.has_value()) {
          return failed;
        }
        if (auto bound = BindLabel(*ok); !bound.has_value()) {
          return bound;
        }
      }
    }
    if (!saw_replace) {
      break;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStrictColumnCheck(
    RegisterId value, std::string_view type_name, std::string_view table_name,
    std::string_view column_name, bool mark_may_abort, std::string_view may_abort_detail) {
  const StrictColumnType strict_type = lowering_internal::ParseStrictColumnType(type_name);
  if (strict_type == StrictColumnType::Any) {
    return {};
  }
  auto msg_const =
      AddConstant(SqlValue::Text("cannot store value in " + std::string{type_name} + " column " +
                                 std::string{table_name} + "." + std::string{column_name}));
  if (!msg_const.has_value()) {
    return std::unexpected(msg_const.error());
  }
  if (auto emitted = Append(StrictTypeCheckInstruction{
          .value = value,
          .message = *msg_const,
          .type = strict_type,
      });
      !emitted.has_value()) {
    return emitted;
  }
  if (mark_may_abort) {
    if (auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(), may_abort_detail);
        !marked.has_value()) {
      return marked;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitStrictTypeChecks(const BoundMutationTarget& target,
                                                       RegisterId first_value_register,
                                                       bool skip_generated) {
  if (!target.strict) {
    return {};
  }
  for (std::size_t col_idx = 0; col_idx < target.columns.size(); ++col_idx) {
    const BoundMutationColumn& col = target.columns[col_idx];
    if (col.rowid_alias || !col.declared_type.has_value()) {
      continue;
    }
    if (skip_generated && col.generated_kind != GeneratedColumnKind::None) {
      continue;
    }
    if (auto checked = EmitStrictColumnCheck(
            RegisterId{static_cast<std::uint32_t>(first_value_register.value() + col_idx)},
            *col.declared_type, target.table_name, col.name, /*mark_may_abort=*/true,
            "unable to mark STRICT type check as may-abort");
        !checked.has_value()) {
      return checked;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitGeneratedColumns(const BoundMutationTarget& target,
                                                       RegisterId values_first,
                                                       RegisterId rowid_register,
                                                       bool virtual_only) {
  if (target.generated_columns.empty()) {
    return {};
  }
  const ScopedRestore restore{
      .slot = mut_->check_register_binding,
      .previous = std::exchange(mut_->check_register_binding,
                                CheckRegisterBinding{
                                    .values_first = values_first,
                                    .rowid_register = rowid_register,
                                    .source_column_begin = target.check_source_column_begin,
                                    .column_count = target.columns.size(),
                                    .rowid_alias = target.rowid_alias,
                                }),
  };
  for (const BoundGeneratedColumn& gen : target.generated_columns) {
    if (virtual_only && gen.kind != GeneratedColumnKind::Virtual) {
      continue;
    }
    const BoundMutationColumn& col = target.columns[gen.column.value];
    const RegisterId dest{values_first.value() + static_cast<std::uint32_t>(gen.column.value)};
    if (auto emitted = EmitExpression(gen.expression, dest); !emitted.has_value()) {
      return emitted;
    }
    if (col.affinity == TypeAffinity::Real) {
      if (auto applied = Append(RealStorageAffinityInstruction{.input = dest, .output = dest});
          !applied.has_value()) {
        return applied;
      }
    } else if (col.affinity != TypeAffinity::None && col.affinity != TypeAffinity::Blob) {
      if (auto applied = Append(
              ApplyAffinityInstruction{.input = dest, .affinity = col.affinity, .output = dest});
          !applied.has_value()) {
        return applied;
      }
    }
    if (target.strict && col.declared_type.has_value()) {
      if (auto checked = EmitStrictColumnCheck(dest, *col.declared_type, target.table_name,
                                               col.name, /*mark_may_abort=*/true,
                                               "unable to mark generated STRICT check may-abort");
          !checked.has_value()) {
        return checked;
      }
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitCheckConstraints(const BoundMutationTarget& target,
                                                       ConflictAction statement_conflict,
                                                       RegisterId values_first,
                                                       RegisterId rowid_register, bool is_update,
                                                       std::optional<Label>& skip_row) {
  if (target.check_constraints.empty()) {
    return {};
  }
  ConflictAction action =
      statement_conflict != ConflictAction::Default ? statement_conflict : ConflictAction::Abort;
  if (action == ConflictAction::Replace) {
    action = ConflictAction::Abort;
  }
  const ScopedRestore restore{
      .slot = mut_->check_register_binding,
      .previous = std::exchange(mut_->check_register_binding,
                                CheckRegisterBinding{
                                    .values_first = values_first,
                                    .rowid_register = rowid_register,
                                    .source_column_begin = target.check_source_column_begin,
                                    .column_count = target.columns.size(),
                                    .rowid_alias = target.rowid_alias,
                                }),
  };
  for (const BoundCheckConstraint& check : target.check_constraints) {
    if (is_update) {
      bool references_updated = check.references_rowid && ActiveUpdateChangesRowId();
      if (!references_updated) {
        for (std::size_t col_idx = 0; col_idx < check.references_column.size(); ++col_idx) {
          if (check.references_column[col_idx] &&
              (IsUpdateColumnEffective(ColumnId{col_idx}) ||
               target.columns[col_idx].generated_kind != GeneratedColumnKind::None)) {
            references_updated = true;
            break;
          }
        }
      }
      if (!references_updated) {
        continue;
      }
    }
    auto result_reg = EmitExpressionAtHome(check.expression);
    if (!result_reg.has_value()) {
      return std::unexpected(result_reg.error());
    }
    auto ok = CreateLabel();
    if (!ok.has_value()) {
      return std::unexpected(ok.error());
    }
    auto jumped = ConvertProgramResult(
        AssumeValue(builder_).EmitJumpIf(*result_reg, JumpCondition::IfTrueOrNull, *ok),
        "unable to emit CHECK constraint pass jump");
    if (!jumped.has_value()) {
      return std::unexpected(jumped.error());
    }
    if (auto failed = EmitConstraintFailure(action, "CHECK constraint failed", skip_row);
        !failed.has_value()) {
      return failed;
    }
    if (auto bound = BindLabel(*ok); !bound.has_value()) {
      return bound;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitPartialIndexGuard(const BoundMutationTarget& target,
                                                        BoundExpressionId predicate,
                                                        std::optional<RegisterId> values_first,
                                                        RegisterId rowid_register,
                                                        Label skip_label) {
  const std::optional<CheckRegisterBinding> next_binding =
      values_first.has_value() ? std::optional<CheckRegisterBinding>{CheckRegisterBinding{
                                     .values_first = *values_first,
                                     .rowid_register = rowid_register,
                                     .source_column_begin = target.check_source_column_begin,
                                     .column_count = target.columns.size(),
                                     .rowid_alias = target.rowid_alias,
                                 }}
                               : mut_->check_register_binding;
  const ScopedRestore restore{
      .slot = mut_->check_register_binding,
      .previous = std::exchange(mut_->check_register_binding, next_binding),
  };
  auto result_reg = EmitExpressionAtHome(predicate);
  if (!result_reg.has_value()) {
    return std::unexpected(result_reg.error());
  }
  auto jumped = ConvertProgramResult(
      AssumeValue(builder_).EmitJumpIf(*result_reg, JumpCondition::IfFalseOrNull, skip_label),
      "unable to emit partial index predicate branch");
  if (!jumped.has_value()) {
    return std::unexpected(jumped.error());
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitGuardedIndexMutation(const BoundMutationTarget& target,
                                                           const BoundIndexMaintenance& maintenance,
                                                           WriteCursorId cursor,
                                                           MutationIndexValueRegisters registers,
                                                           bool is_insert) {
  std::optional<Label> skip_index;
  if (maintenance.partial_predicate.has_value()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    skip_index = *label;
    if (auto guard = EmitPartialIndexGuard(target, *maintenance.partial_predicate,
                                           registers.first_values, registers.rowid, *skip_index);
        !guard.has_value()) {
      return guard;
    }
  }
  auto key = EmitMutationIndexKey(target, maintenance, registers);
  if (!key.has_value()) {
    return std::unexpected(key.error());
  }
  if (is_insert) {
    if (auto inserted = Append(InsertIndexInstruction{
            .cursor = cursor,
            .first_value = AssumeValue(mut_->mutation_index_key_first),
            .value_count = *key,
        });
        !inserted.has_value()) {
      return inserted;
    }
  } else {
    if (auto deleted = Append(DeleteIndexInstruction{
            .cursor = cursor,
            .first_value = AssumeValue(mut_->mutation_index_key_first),
            .value_count = *key,
        });
        !deleted.has_value()) {
      return deleted;
    }
  }
  if (skip_index.has_value()) {
    if (auto bound = BindLabel(*skip_index); !bound.has_value()) {
      return bound;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitConflictRowDelete(const BoundMutationTarget& target,
                                                        RegisterId rowid_register) {
  if (!mut_->conflict_read_cursor.has_value()) {
    if (!mut_->conflict_delete_id.has_value()) {
      return std::unexpected(InternalFailure("REPLACE conflict delete has no descriptor"));
    }
    return Append(DeleteConflictingRowInstruction{
        .descriptor = *mut_->conflict_delete_id,
        .rowid = rowid_register,
    });
  }
  if (!mut_->conflict_row_first.has_value() || !mut_->conflict_delete_id.has_value()) {
    return std::unexpected(InternalFailure("REPLACE conflict delete resources are incomplete"));
  }
  const CursorId read_cursor = *mut_->conflict_read_cursor;
  const RegisterId row_first = *mut_->conflict_row_first;
  const ConflictDeleteId delete_id = *mut_->conflict_delete_id;
  auto done = CreateLabel();
  if (!done.has_value()) {
    return std::unexpected(done.error());
  }
  auto sought =
      ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(read_cursor, rowid_register, *done),
                           "unable to emit conflict row seek");
  if (!sought.has_value()) {
    return std::unexpected(sought.error());
  }
  for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
    const RegisterId col_reg{row_first.value() + static_cast<std::uint32_t>(col_idx)};
    const std::optional<TypeAffinity> missing_aff =
        (target.columns[col_idx].missing_record_value != nullptr &&
         target.columns[col_idx].missing_record_value->type() != SqlValueType::Null)
            ? std::optional<TypeAffinity>{target.columns[col_idx].affinity}
            : std::nullopt;
    if (auto read = Append(ReadFieldInstruction{
            .cursor = read_cursor,
            .field = CursorFieldId{static_cast<std::uint32_t>(col_idx)},
            .output = col_reg,
            .missing_value_affinity = missing_aff,
        });
        !read.has_value()) {
      return read;
    }
    if (target.columns[col_idx].generated_kind != GeneratedColumnKind::Virtual &&
        target.columns[col_idx].affinity == TypeAffinity::Real) {
      if (auto real = Append(RealAffinityInstruction{.input = col_reg, .output = col_reg});
          !real.has_value()) {
        return real;
      }
    }
  }
  if (target.has_virtual_columns && !target.generated_columns.empty()) {
    if (auto gen = EmitGeneratedColumns(target, row_first, rowid_register, true);
        !gen.has_value()) {
      return gen;
    }
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (index_cursor.target_index >= target.indexes.size()) {
      return std::unexpected(
          InternalFailure("conflict delete index cursor metadata is incomplete"));
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated = EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                                MutationIndexValueRegisters{
                                                    .first_values = row_first,
                                                    .rowid = rowid_register,
                                                },
                                                false);
        !mutated.has_value()) {
      return mutated;
    }
  }
  if (auto deleted = Append(DeleteConflictingRowInstruction{
          .descriptor = delete_id,
          .rowid = rowid_register,
      });
      !deleted.has_value()) {
    return deleted;
  }
  if (auto cleared = Append(NullRowInstruction{
          .cursor = read_cursor,
          .enabled = false,
      });
      !cleared.has_value()) {
    return cleared;
  }
  return BindLabel(*done);
}

LoweringResult<void> PlanLowerer::EmitUniquenessChecks(
    const BoundMutationTarget& target, ConflictAction statement_conflict, RegisterId values_first,
    RegisterId new_rowid_register, std::optional<RegisterId> ignored_rowid_register, bool is_update,
    std::optional<Label>& skip_row) {
  const ConflictAction rowid_action =
      EffectiveConflictAction(statement_conflict, target.rowid_primary_key_conflict);
  const bool check_rowid = !is_update || ActiveUpdateChangesRowId();

  const auto emit_rowid = [&](bool replace_phase) -> LoweringResult<void> {
    if (!check_rowid || (rowid_action == ConflictAction::Replace) != replace_phase) {
      return {};
    }
    if (!replace_phase && rowid_action == ConflictAction::Abort) {
      if (!is_update) {
        auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                           "unable to mark rowid check abort");
        if (!marked.has_value()) {
          return marked;
        }
        if (target.indexes.empty() && !target.autoincrement) {
          return {};
        }
        return Append(CheckInsertRowIdInstruction{
            .cursor = AssumeValue(mut_->write_cursor),
            .rowid = new_rowid_register,
        });
      }
      if (!target.indexes.empty()) {
        return Append(CheckUpdateRowIdInstruction{
            .cursor = AssumeValue(mut_->write_cursor),
            .old_rowid = AssumeValue(ignored_rowid_register),
            .new_rowid = new_rowid_register,
        });
      }
      return {};
    }
    auto ok = CreateLabel();
    if (!ok.has_value()) {
      return std::unexpected(ok.error());
    }
    auto checked = ConvertProgramResult(
        AssumeValue(builder_).EmitCheckRowIdExists(AssumeValue(mut_->write_cursor),
                                                   new_rowid_register, ignored_rowid_register, *ok),
        "unable to emit rowid conflict check");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
    if (replace_phase) {
      if (auto deleted = EmitConflictRowDelete(target, new_rowid_register); !deleted.has_value()) {
        return deleted;
      }
    } else {
      if (auto failed = EmitConstraintFailure(rowid_action, "UNIQUE constraint failed", skip_row);
          !failed.has_value()) {
        return failed;
      }
    }
    return BindLabel(*ok);
  };

  const auto emit_indexes = [&](bool replace_phase) -> LoweringResult<void> {
    for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
      if (!index_cursor.updated_by_statement) {
        continue;
      }
      if (index_cursor.target_index >= target.indexes.size()) {
        return std::unexpected(InternalFailure("mutation index cursor metadata is incomplete"));
      }
      const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
      if (!maintenance.unique) {
        continue;
      }
      const ConflictAction idx_action =
          EffectiveConflictAction(statement_conflict, maintenance.conflict_action);
      if ((idx_action == ConflictAction::Replace) != replace_phase) {
        continue;
      }
      std::optional<Label> skip_index;
      if (maintenance.partial_predicate.has_value()) {
        auto label = CreateLabel();
        if (!label.has_value()) {
          return std::unexpected(label.error());
        }
        skip_index = *label;
        if (auto guard = EmitPartialIndexGuard(target, *maintenance.partial_predicate, values_first,
                                               new_rowid_register, *skip_index);
            !guard.has_value()) {
          return guard;
        }
      }
      auto key = EmitMutationIndexKey(target, maintenance,
                                      MutationIndexValueRegisters{
                                          .first_values = values_first,
                                          .rowid = new_rowid_register,
                                      });
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      if (!replace_phase && idx_action == ConflictAction::Abort) {
        auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                           "unable to mark unique index abort");
        if (!marked.has_value()) {
          return marked;
        }
        if (auto checked = Append(CheckUniqueIndexInstruction{
                .cursor = index_cursor.cursor,
                .first_key = AssumeValue(mut_->mutation_index_key_first),
                .key_count = maintenance.key_term_count,
                .ignored_rowid = ignored_rowid_register,
            });
            !checked.has_value()) {
          return checked;
        }
      } else {
        if (!mut_->mutation_conflict_rowid_register.has_value()) {
          return std::unexpected(
              InternalFailure("unique conflict check has no conflict rowid reg"));
        }
        auto ok = CreateLabel();
        if (!ok.has_value()) {
          return std::unexpected(ok.error());
        }
        auto found = ConvertProgramResult(
            AssumeValue(builder_).EmitFindUniqueIndexConflict(
                index_cursor.cursor, AssumeValue(mut_->mutation_index_key_first),
                ignored_rowid_register, *mut_->mutation_conflict_rowid_register, *ok),
            "unable to emit unique index conflict check");
        if (!found.has_value()) {
          return std::unexpected(found.error());
        }
        if (replace_phase) {
          if (auto deleted = EmitConflictRowDelete(target, *mut_->mutation_conflict_rowid_register);
              !deleted.has_value()) {
            return deleted;
          }
        } else {
          if (auto failed = EmitConstraintFailure(idx_action, "UNIQUE constraint failed", skip_row);
              !failed.has_value()) {
            return failed;
          }
        }
        if (auto bound = BindLabel(*ok); !bound.has_value()) {
          return bound;
        }
      }
      if (skip_index.has_value()) {
        if (auto bound = BindLabel(*skip_index); !bound.has_value()) {
          return bound;
        }
      }
    }
    return {};
  };

  // Phase A: all non-REPLACE checks first so IGNORE/FAIL/ABORT/ROLLBACK fire before any delete.
  if (auto r = emit_rowid(false); !r.has_value()) {
    return r;
  }
  if (auto r = emit_indexes(false); !r.has_value()) {
    return r;
  }
  // Phase B: REPLACE conflict deletions (indexes, then rowid).
  if (auto r = emit_indexes(true); !r.has_value()) {
    return r;
  }
  return emit_rowid(true);
}

LoweringResult<void> PlanLowerer::EmitLoadInsertDefaults(const BoundMutationTarget& target) {
  auto null_constant = EnsureNullConstant();
  if (!null_constant.has_value()) {
    return std::unexpected(null_constant.error());
  }
  for (std::size_t index = 0; index < target.columns.size(); ++index) {
    const BoundMutationColumn& column = target.columns[index];
    const RegisterId dest{AssumeValue(mut_->insert_values_first).value() +
                          static_cast<std::uint32_t>(index)};
    if (!column.rowid_alias && column.omitted_in_insert && column.default_expression.has_value()) {
      if (auto emitted = EmitExpression(*column.default_expression, dest); !emitted.has_value()) {
        return emitted;
      }
    } else {
      const ConstantId initial =
          column.omitted_in_insert
              ? mut_->insert_default_constants[index].value_or(AssumeValue(null_constant))
              : AssumeValue(null_constant);
      if (auto loaded = Append(LoadConstantInstruction{.constant = initial, .output = dest});
          !loaded.has_value()) {
        return loaded;
      }
    }
  }
  return Append(LoadConstantInstruction{
      .constant = AssumeValue(null_constant),
      .output = AssumeValue(mut_->insert_rowid_register),
  });
}

LoweringResult<void> PlanLowerer::EmitInsertValuesInputs(const BoundMutationTarget& target) {
  const auto values = bound_insert_->values();
  auto null_constant = EnsureNullConstant();
  if (!null_constant.has_value()) {
    return std::unexpected(null_constant.error());
  }
  for (std::size_t index = 0; index < target.columns.size(); ++index) {
    const BoundMutationColumn& column = target.columns[index];
    const RegisterId destination{AssumeValue(mut_->insert_values_first).value() +
                                 static_cast<std::uint32_t>(index)};
    if (column.rowid_alias) {
      if (auto loaded = Append(LoadConstantInstruction{.constant = AssumeValue(null_constant),
                                                       .output = destination});
          !loaded.has_value()) {
        return loaded;
      }
      continue;
    }
    const auto expression =
        EffectiveMutationExpression(values, BoundMutationField{.column = column.column});
    if (expression.has_value()) {
      if (auto emitted = EmitExpression(*expression, destination); !emitted.has_value()) {
        return emitted;
      }
    } else if (column.omitted_in_insert && column.default_expression.has_value()) {
      if (auto emitted = EmitExpression(*column.default_expression, destination);
          !emitted.has_value()) {
        return emitted;
      }
    } else {
      const ConstantId initial =
          column.omitted_in_insert
              ? mut_->insert_default_constants[index].value_or(AssumeValue(null_constant))
              : AssumeValue(null_constant);
      if (auto loaded = Append(LoadConstantInstruction{.constant = initial, .output = destination});
          !loaded.has_value()) {
        return loaded;
      }
    }
  }
  const auto rowid = EffectiveMutationExpression(
      values, BoundMutationField{.column = target.rowid_alias, .rowid = true});
  if (rowid.has_value()) {
    return EmitExpression(*rowid, AssumeValue(mut_->insert_rowid_register));
  }
  return Append(LoadConstantInstruction{
      .constant = AssumeValue(null_constant),
      .output = AssumeValue(mut_->insert_rowid_register),
  });
}

LoweringResult<void> PlanLowerer::EmitUpsertDoUpdateHandler(const BoundMutationTarget& target,
                                                            const BoundUpsertClause& clause,
                                                            UpsertHandlerLabels labels) {
  const Label entry_label = labels.entry;
  const Label skip_row = labels.skip_row;
  if (!mut_->upsert_read_cursor.has_value() || !mut_->upsert_target_row_first.has_value() ||
      !mut_->upsert_new_values_first.has_value() || !mut_->upsert_new_rowid_register.has_value() ||
      !mut_->mutation_conflict_rowid_register.has_value() ||
      !mut_->insert_record_register.has_value() || !mut_->write_cursor.has_value()) {
    return std::unexpected(InternalFailure("UPSERT DO UPDATE lowering resources are incomplete"));
  }
  const ScopedRestore restore_clause{
      .slot = mut_->active_upsert_clause,
      .previous = std::exchange(mut_->active_upsert_clause, &clause),
  };

  if (auto bound = BindLabel(entry_label); !bound.has_value()) {
    return bound;
  }
  const CursorId read_cursor = *mut_->upsert_read_cursor;
  const RegisterId target_row_first = *mut_->upsert_target_row_first;
  const RegisterId conflict_rowid = *mut_->mutation_conflict_rowid_register;
  const RegisterId new_values_first = *mut_->upsert_new_values_first;
  const RegisterId new_rowid = *mut_->upsert_new_rowid_register;
  const std::span<const BoundUpdateAssignment> assignments = clause.assignments;
  const auto rowid_expr = EffectiveMutationExpression(
      assignments, BoundMutationField{.column = target.rowid_alias, .rowid = true});

  // Compute which indexes are affected by this DO UPDATE clause and scope updated_by_statement
  // before emitting target-row reads so unused target columns can be pruned accurately.
  std::vector<bool> saved_updated;
  saved_updated.reserve(mut_->index_write_cursors.size());
  bool any_affected_index = false;
  for (MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    saved_updated.push_back(index_cursor.updated_by_statement);
    auto affected = UpdateAssignmentsAffectIndex(target, assignments,
                                                 target.indexes[index_cursor.target_index]);
    if (!affected.has_value()) {
      for (std::size_t k = 0U; k < saved_updated.size(); ++k) {
        mut_->index_write_cursors[k].updated_by_statement = saved_updated[k];
      }
      return std::unexpected(affected.error());
    }
    index_cursor.updated_by_statement = *affected;
    any_affected_index = any_affected_index || *affected;
  }
  struct RestoreIndexUpdatedFlags {
    std::vector<MutationIndexCursor>& cursors;
    std::vector<bool> saved;
    ~RestoreIndexUpdatedFlags() {
      for (std::size_t i = 0U; i < saved.size() && i < cursors.size(); ++i) {
        cursors[i].updated_by_statement = saved[i];
      }
    }
  };
  const RestoreIndexUpdatedFlags restore_indexes{
      .cursors = mut_->index_write_cursors,
      .saved = std::move(saved_updated),
  };

  std::vector<std::uint8_t> target_col_needed(target.columns.size(), 1U);
  if (!target.has_virtual_columns && bound_insert_ != nullptr &&
      bound_insert_->target_source_id().has_value()) {
    std::vector<BoundExpressionId> roots;
    roots.reserve(assignments.size() + 2U);
    if (clause.where.has_value()) {
      roots.push_back(*clause.where);
    }
    if (rowid_expr.has_value()) {
      roots.push_back(*rowid_expr);
    }
    std::vector<std::uint8_t> assigned_col(target.columns.size(), 0U);
    for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
      const BoundMutationColumn& col = target.columns[col_idx];
      if (col.generated_kind != GeneratedColumnKind::None || col.rowid_alias) {
        continue;
      }
      if (const auto expr =
              EffectiveMutationExpression(assignments, BoundMutationField{.column = col.column});
          expr.has_value()) {
        roots.push_back(*expr);
        assigned_col[col_idx] = 1U;
      }
    }
    std::vector<std::uint8_t> expr_required;
    const std::size_t target_begin = bound_insert_->target_source_column_begin();
    if (TryCollectMutationExpressionColumns(roots, expr_required) &&
        target_begin + target.columns.size() <= expr_required.size()) {
      std::vector<std::uint8_t> pruned(target.columns.size(), 0U);
      bool prune_ok = true;
      for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
        const BoundMutationColumn& col = target.columns[col_idx];
        if (col.rowid_alias) {
          continue;
        }
        if (expr_required[target_begin + col_idx] != 0U ||
            (col.generated_kind == GeneratedColumnKind::None && assigned_col[col_idx] == 0U)) {
          pruned[col_idx] = 1U;
        }
      }
      for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
        if (!index_cursor.updated_by_statement) {
          continue;
        }
        const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
        if (maintenance.partial_predicate.has_value()) {
          prune_ok = false;
          break;
        }
        for (const BoundIndexTerm& term : maintenance.terms) {
          if (term.expression.has_value()) {
            prune_ok = false;
            break;
          }
          if (term.column.has_value()) {
            const std::optional<std::uint32_t> target_idx = TargetColumnIndex(target, *term.column);
            if (!target_idx.has_value()) {
              prune_ok = false;
              break;
            }
            if (!target.columns[*target_idx].rowid_alias) {
              pruned[*target_idx] = 1U;
            }
          }
        }
        if (!prune_ok) {
          break;
        }
      }
      if (prune_ok) {
        target_col_needed = std::move(pruned);
      }
    }
  }
  const bool need_target_row =
      target.has_virtual_columns ||
      std::ranges::any_of(target_col_needed, [](std::uint8_t v) { return v != 0U; });

  std::optional<Label> missing_label;
  if (need_target_row) {
    auto created = CreateLabel();
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    missing_label = *created;
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = read_cursor});
        !opened.has_value()) {
      return opened;
    }
    auto sought =
        ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(
                                 read_cursor, conflict_rowid, *missing_label, RowIdSeekMode::Equal),
                             "unable to emit UPSERT conflict row seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
    for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
      if (target_col_needed[col_idx] == 0U ||
          (target.columns[col_idx].rowid_alias && !target.has_virtual_columns)) {
        continue;
      }
      const RegisterId col_reg{target_row_first.value() + static_cast<std::uint32_t>(col_idx)};
      const std::optional<TypeAffinity> missing_aff =
          (target.columns[col_idx].missing_record_value != nullptr &&
           target.columns[col_idx].missing_record_value->type() != SqlValueType::Null)
              ? std::optional<TypeAffinity>{target.columns[col_idx].affinity}
              : std::nullopt;
      if (auto read = Append(ReadFieldInstruction{
              .cursor = read_cursor,
              .field = CursorFieldId{static_cast<std::uint32_t>(col_idx)},
              .output = col_reg,
              .missing_value_affinity = missing_aff,
          });
          !read.has_value()) {
        return read;
      }
      if (target.columns[col_idx].generated_kind != GeneratedColumnKind::Virtual &&
          target.columns[col_idx].affinity == TypeAffinity::Real) {
        if (auto real = Append(RealAffinityInstruction{.input = col_reg, .output = col_reg});
            !real.has_value()) {
          return real;
        }
      }
    }
    if (target.has_virtual_columns && !target.generated_columns.empty()) {
      if (auto gen = EmitGeneratedColumns(target, target_row_first, conflict_rowid, true);
          !gen.has_value()) {
        return gen;
      }
    }
    if (auto closed = Append(CloseCursorInstruction{.cursor = read_cursor}); !closed.has_value()) {
      return closed;
    }
  }
  if (!labels.insert_preapply_affinity && mut_->insert_values_first.has_value()) {
    for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
      const BoundMutationColumn& col = target.columns[col_idx];
      if (col.rowid_alias || col.generated_kind == GeneratedColumnKind::Virtual ||
          col.affinity != TypeAffinity::Real) {
        continue;
      }
      const RegisterId excl_reg{mut_->insert_values_first->value() +
                                static_cast<std::uint32_t>(col_idx)};
      if (auto real = Append(RealAffinityInstruction{.input = excl_reg, .output = excl_reg});
          !real.has_value()) {
        return real;
      }
    }
  }
  if (clause.where.has_value()) {
    if (auto pred = EmitPredicate(*clause.where, skip_row); !pred.has_value()) {
      return pred;
    }
  }

  const RegisterId effective_new_rowid = rowid_expr.has_value() ? new_rowid : conflict_rowid;
  if (rowid_expr.has_value()) {
    if (auto emitted = EmitExpression(*rowid_expr, new_rowid); !emitted.has_value()) {
      return emitted;
    }
    if (auto integer = Append(MustBeIntegerInstruction{.input = new_rowid, .output = new_rowid});
        !integer.has_value()) {
      return integer;
    }
  }
  for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
    const BoundMutationColumn& column = target.columns[col_idx];
    const RegisterId dest{new_values_first.value() + static_cast<std::uint32_t>(col_idx)};
    if (column.generated_kind != GeneratedColumnKind::None || column.rowid_alias) {
      auto null_const = EnsureNullConstant();
      if (!null_const.has_value()) {
        return std::unexpected(null_const.error());
      }
      if (auto loaded = Append(LoadConstantInstruction{.constant = *null_const, .output = dest});
          !loaded.has_value()) {
        return loaded;
      }
      continue;
    }
    const auto assignment =
        EffectiveMutationExpression(assignments, BoundMutationField{.column = column.column});
    if (assignment.has_value()) {
      if (auto emitted = EmitExpression(*assignment, dest); !emitted.has_value()) {
        return emitted;
      }
    } else {
      const RegisterId src{target_row_first.value() + static_cast<std::uint32_t>(col_idx)};
      if (auto copied = Append(CopyInstruction{.input = src, .output = dest});
          !copied.has_value()) {
        return copied;
      }
    }
  }

  // SQLite enforces ABORT for all constraints inside UPSERT DO UPDATE.
  std::optional<Label> skip_slot = skip_row;
  if (auto nn = EmitNotNullChecks(target, ConflictAction::Abort, new_values_first, true, skip_slot,
                                  false);
      !nn.has_value()) {
    return nn;
  }
  const bool has_generated = !target.generated_columns.empty();
  const bool preapply_affinity =
      target.strict || has_generated || any_affected_index || !target.check_constraints.empty();
  const TableRecordAffinityMode affinity_mode = preapply_affinity
                                                    ? TableRecordAffinityMode::AffinityPreapplied
                                                    : TableRecordAffinityMode::ApplyColumnAffinity;
  if (preapply_affinity) {
    if (auto applied = EmitMutationValueAffinity(target, new_values_first, has_generated);
        !applied.has_value()) {
      return applied;
    }
  }
  if (auto strict = EmitStrictTypeChecks(target, new_values_first, has_generated);
      !strict.has_value()) {
    return strict;
  }
  if (has_generated) {
    if (auto gen = EmitGeneratedColumns(target, new_values_first, effective_new_rowid, false);
        !gen.has_value()) {
      return gen;
    }
    if (auto gen_nn = EmitNotNullChecks(target, ConflictAction::Abort, new_values_first, true,
                                        skip_slot, true);
        !gen_nn.has_value()) {
      return gen_nn;
    }
  }
  if (auto checks = EmitCheckConstraints(target, ConflictAction::Abort, new_values_first,
                                         effective_new_rowid, true, skip_slot);
      !checks.has_value()) {
    return checks;
  }
  if (auto unique = EmitUniquenessChecks(target, ConflictAction::Abort, new_values_first,
                                         effective_new_rowid, conflict_rowid, true, skip_slot);
      !unique.has_value()) {
    return unique;
  }
  if (auto built = Append(BuildTableRecordInstruction{
          .cursor = *mut_->write_cursor,
          .first_value = new_values_first,
          .value_count = static_cast<std::uint32_t>(target.columns.size()),
          .output = *mut_->insert_record_register,
          .affinity_mode = affinity_mode,
      });
      !built.has_value()) {
    return built;
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (!index_cursor.updated_by_statement) {
      continue;
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated = EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                                MutationIndexValueRegisters{
                                                    .first_values = target_row_first,
                                                    .rowid = conflict_rowid,
                                                },
                                                false);
        !mutated.has_value()) {
      return mutated;
    }
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (!index_cursor.updated_by_statement) {
      continue;
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated = EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                                MutationIndexValueRegisters{
                                                    .first_values = new_values_first,
                                                    .rowid = effective_new_rowid,
                                                },
                                                true);
        !mutated.has_value()) {
      return mutated;
    }
  }
  if (auto updated = Append(UpdateTableInstruction{
          .cursor = *mut_->write_cursor,
          .old_rowid = conflict_rowid,
          .new_rowid = effective_new_rowid,
          .record = *mut_->insert_record_register,
      });
      !updated.has_value()) {
    return updated;
  }
  if (auto jumped = EmitJump(skip_row); !jumped.has_value()) {
    return jumped;
  }
  if (missing_label.has_value()) {
    if (auto bound = BindLabel(*missing_label); !bound.has_value()) {
      return bound;
    }
    if (auto closed = Append(CloseCursorInstruction{.cursor = read_cursor}); !closed.has_value()) {
      return closed;
    }
    return EmitJump(skip_row);
  }
  return {};
}

class PlanLowerer::UpsertConflictEmitter final {
 public:
  struct Result {
    std::vector<std::optional<Label>> clause_labels;
    bool any_do_update_emitted = false;
  };

  [[nodiscard]] static LoweringResult<Result> Run(PlanLowerer& lowerer,
                                                  const BoundMutationTarget& target,
                                                  ConflictAction conflict,
                                                  std::span<const BoundUpsertClause> upserts,
                                                  std::optional<Label>& skip_row) {
    auto ensured_skip = lowerer.EnsureSkipRowLabel(skip_row);
    if (!ensured_skip.has_value()) {
      return std::unexpected(ensured_skip.error());
    }
    const std::optional<RegisterId> conflict_reg = lowerer.mut_->mutation_conflict_rowid_register;
    if (!conflict_reg.has_value()) {
      return std::unexpected(lowerer.InternalFailure("UPSERT conflict rowid register is missing"));
    }
    UpsertConflictEmitter emitter{lowerer,  target,        conflict,     upserts,
                                  skip_row, *ensured_skip, *conflict_reg};
    return emitter.Emit();
  }

  UpsertConflictEmitter(const UpsertConflictEmitter&) = delete;
  UpsertConflictEmitter& operator=(const UpsertConflictEmitter&) = delete;
  UpsertConflictEmitter(UpsertConflictEmitter&&) = delete;
  UpsertConflictEmitter& operator=(UpsertConflictEmitter&&) = delete;

 private:
  struct IndexProbeTarget {
    std::size_t index_position = 0U;
    std::size_t clause_index = 0U;
  };

  UpsertConflictEmitter(PlanLowerer& lowerer, const BoundMutationTarget& target,
                        ConflictAction conflict, std::span<const BoundUpsertClause> upserts,
                        std::optional<Label>& skip_row, Label skip_label,
                        RegisterId conflict_rowid_reg)
      : lowerer_(lowerer),
        target_(target),
        conflict_(conflict),
        upserts_(upserts),
        skip_row_(skip_row),
        skip_label_(skip_label),
        conflict_rowid_reg_(conflict_rowid_reg),
        clause_labels_(upserts.size()),
        index_checked_(target.indexes.size(), false) {}

  [[nodiscard]] LoweringResult<Result> Emit() {
    std::optional<std::size_t> catch_all_clause;
    for (std::size_t ci = 0U; ci < upserts_.size(); ++ci) {
      if (upserts_[ci].target_kind == BoundUpsertTargetKind::CatchAll) {
        catch_all_clause = ci;
        break;
      }
    }

    const bool rowid_supplied =
        std::ranges::any_of(
            lowerer_.bound_insert_->values(),
            [](const BoundInsertValue& v) noexcept { return v.effective && v.target.rowid; }) ||
        std::ranges::any_of(
            lowerer_.bound_insert_->target_fields(),
            [](const BoundInsertTargetField& f) noexcept { return f.effective && f.target.rowid; });
    rowid_checked_ = !rowid_supplied;

    // Phase 1: Probe explicitly targeted ON CONFLICT clauses in statement order.
    if (auto targeted = EmitTargetedClauses(); !targeted.has_value()) {
      return std::unexpected(targeted.error());
    }

    // Phase 2: Probe any remaining untargeted constraints.
    if (catch_all_clause.has_value()) {
      if (auto caught = EmitCatchAllProbes(*catch_all_clause); !caught.has_value()) {
        return std::unexpected(caught.error());
      }
    } else {
      const ConflictAction rowid_action =
          EffectiveConflictAction(conflict_, target_.rowid_primary_key_conflict);
      if (auto r = EmitUntargetedRowId(rowid_action, false); !r.has_value()) {
        return std::unexpected(r.error());
      }
      if (auto r = EmitUntargetedIndexes(false); !r.has_value()) {
        return std::unexpected(r.error());
      }
      if (auto r = EmitUntargetedIndexes(true); !r.has_value()) {
        return std::unexpected(r.error());
      }
      if (auto r = EmitUntargetedRowId(rowid_action, true); !r.has_value()) {
        return std::unexpected(r.error());
      }
    }

    return Result{
        .clause_labels = std::move(clause_labels_),
        .any_do_update_emitted = any_do_update_emitted_,
    };
  }

  [[nodiscard]] const MutationIndexCursor* FindIndexCursor(std::size_t target_idx) const noexcept {
    for (const MutationIndexCursor& ic : lowerer_.mut_->index_write_cursors) {
      if (ic.target_index == target_idx) {
        return &ic;
      }
    }
    return nullptr;
  }

  [[nodiscard]] LoweringResult<Label> EnsureClauseLabel(std::size_t ci) {
    if (const std::optional<Label> existing = clause_labels_[ci]; existing.has_value()) {
      return *existing;
    }
    auto lbl = lowerer_.CreateLabel();
    if (!lbl.has_value()) {
      return std::unexpected(lbl.error());
    }
    clause_labels_[ci] = *lbl;
    any_do_update_emitted_ = true;
    return *lbl;
  }

  [[nodiscard]] LoweringResult<void> EmitUpsertHit(std::size_t ci, bool is_rowid) {
    if (!upserts_[ci].is_do_update) {
      return lowerer_.EmitJump(skip_label_);
    }
    if (is_rowid) {
      if (auto copied = lowerer_.Append(CopyInstruction{
              .input = AssumeValue(lowerer_.mut_->insert_rowid_register),
              .output = conflict_rowid_reg_,
          });
          !copied.has_value()) {
        return copied;
      }
    }
    auto handler = EnsureClauseLabel(ci);
    if (!handler.has_value()) {
      return std::unexpected(handler.error());
    }
    return lowerer_.EmitJump(*handler);
  }

  [[nodiscard]] LoweringResult<void> EmitInsertIndexProbeKey(
      const BoundIndexMaintenance& maintenance, std::optional<Label>& skip_index) {
    if (const std::optional<BoundExpressionId> partial = maintenance.partial_predicate;
        partial.has_value()) {
      auto lbl = lowerer_.CreateLabel();
      if (!lbl.has_value()) {
        return std::unexpected(lbl.error());
      }
      skip_index = *lbl;
      if (auto guard = lowerer_.EmitPartialIndexGuard(
              target_, *partial, AssumeValue(lowerer_.mut_->insert_values_first),
              AssumeValue(lowerer_.mut_->insert_rowid_register), *lbl);
          !guard.has_value()) {
        return guard;
      }
    }
    auto key = lowerer_.EmitMutationIndexKey(
        target_, maintenance,
        MutationIndexValueRegisters{
            .first_values = AssumeValue(lowerer_.mut_->insert_values_first),
            .rowid = AssumeValue(lowerer_.mut_->insert_rowid_register),
        });
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitProbeRowIdForClause(std::size_t ci) {
    auto ok = lowerer_.CreateLabel();
    if (!ok.has_value()) {
      return std::unexpected(ok.error());
    }
    auto checked = lowerer_.ConvertProgramResult(
        AssumeValue(lowerer_.builder_)
            .EmitCheckRowIdExists(AssumeValue(lowerer_.mut_->write_cursor),
                                  AssumeValue(lowerer_.mut_->insert_rowid_register), std::nullopt,
                                  *ok),
        "unable to emit UPSERT rowid conflict probe");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
    if (auto hit = EmitUpsertHit(ci, true); !hit.has_value()) {
      return hit;
    }
    return lowerer_.BindLabel(*ok);
  }

  [[nodiscard]] LoweringResult<void> EmitProbeIndexForClause(IndexProbeTarget probe) {
    const MutationIndexCursor* ic = FindIndexCursor(probe.index_position);
    if (ic == nullptr || probe.index_position >= target_.indexes.size()) {
      return std::unexpected(
          lowerer_.InternalFailure("UPSERT index cursor metadata is incomplete"));
    }
    const BoundIndexMaintenance& maintenance = target_.indexes[probe.index_position];
    std::optional<Label> skip_index;
    if (auto prepared = EmitInsertIndexProbeKey(maintenance, skip_index); !prepared.has_value()) {
      return prepared;
    }
    auto ok = lowerer_.CreateLabel();
    if (!ok.has_value()) {
      return std::unexpected(ok.error());
    }
    auto found = lowerer_.ConvertProgramResult(
        AssumeValue(lowerer_.builder_)
            .EmitFindUniqueIndexConflict(ic->cursor,
                                         AssumeValue(lowerer_.mut_->mutation_index_key_first),
                                         std::nullopt, conflict_rowid_reg_, *ok),
        "unable to emit UPSERT unique index conflict probe");
    if (!found.has_value()) {
      return std::unexpected(found.error());
    }
    if (auto hit = EmitUpsertHit(probe.clause_index, false); !hit.has_value()) {
      return hit;
    }
    if (auto bound = lowerer_.BindLabel(*ok); !bound.has_value()) {
      return bound;
    }
    if (skip_index.has_value()) {
      if (auto bound = lowerer_.BindLabel(*skip_index); !bound.has_value()) {
        return bound;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitTargetedClauses() {
    for (std::size_t ci = 0U; ci < upserts_.size(); ++ci) {
      const BoundUpsertClause& clause = upserts_[ci];
      if (clause.target_kind == BoundUpsertTargetKind::CatchAll) {
        break;
      }
      if (clause.target_kind == BoundUpsertTargetKind::RowId) {
        if (rowid_checked_) {
          continue;
        }
        rowid_checked_ = true;
        if (auto probed = EmitProbeRowIdForClause(ci); !probed.has_value()) {
          return probed;
        }
      } else if (clause.target_kind == BoundUpsertTargetKind::Index) {
        const std::optional<std::size_t> target_index = clause.target_index;
        if (!target_index.has_value()) {
          continue;
        }
        const std::size_t idx_pos = *target_index;
        if (idx_pos >= target_.indexes.size() || index_checked_[idx_pos]) {
          continue;
        }
        index_checked_[idx_pos] = true;
        if (auto probed = EmitProbeIndexForClause({.index_position = idx_pos, .clause_index = ci});
            !probed.has_value()) {
          return probed;
        }
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitCatchAllProbes(std::size_t catch_all_clause) {
    if (!rowid_checked_) {
      rowid_checked_ = true;
      if (auto probed = EmitProbeRowIdForClause(catch_all_clause); !probed.has_value()) {
        return probed;
      }
    }
    for (const MutationIndexCursor& ic : lowerer_.mut_->index_write_cursors) {
      const std::size_t idx_pos = ic.target_index;
      if (idx_pos >= target_.indexes.size() || !target_.indexes[idx_pos].unique ||
          index_checked_[idx_pos]) {
        continue;
      }
      index_checked_[idx_pos] = true;
      if (auto probed = EmitProbeIndexForClause(
              {.index_position = idx_pos, .clause_index = catch_all_clause});
          !probed.has_value()) {
        return probed;
      }
    }
    return {};
  }

  [[nodiscard]] LoweringResult<void> EmitUntargetedRowId(ConflictAction rowid_action,
                                                         bool replace_phase) {
    if (rowid_checked_ || (rowid_action == ConflictAction::Replace) != replace_phase) {
      return {};
    }
    if (!replace_phase && rowid_action == ConflictAction::Abort) {
      auto marked = lowerer_.ConvertProgramResult(AssumeValue(lowerer_.builder_).MarkMayAbort(),
                                                  "unable to mark untargeted rowid abort");
      if (!marked.has_value()) {
        return marked;
      }
      if (target_.indexes.empty() && !target_.autoincrement) {
        return {};
      }
      return lowerer_.Append(CheckInsertRowIdInstruction{
          .cursor = AssumeValue(lowerer_.mut_->write_cursor),
          .rowid = AssumeValue(lowerer_.mut_->insert_rowid_register),
      });
    }
    auto ok = lowerer_.CreateLabel();
    if (!ok.has_value()) {
      return std::unexpected(ok.error());
    }
    auto checked = lowerer_.ConvertProgramResult(
        AssumeValue(lowerer_.builder_)
            .EmitCheckRowIdExists(AssumeValue(lowerer_.mut_->write_cursor),
                                  AssumeValue(lowerer_.mut_->insert_rowid_register), std::nullopt,
                                  *ok),
        "unable to emit untargeted rowid conflict check");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
    if (replace_phase) {
      if (auto del = lowerer_.EmitConflictRowDelete(
              target_, AssumeValue(lowerer_.mut_->insert_rowid_register));
          !del.has_value()) {
        return del;
      }
    } else {
      if (auto fail =
              lowerer_.EmitConstraintFailure(rowid_action, "UNIQUE constraint failed", skip_row_);
          !fail.has_value()) {
        return fail;
      }
    }
    return lowerer_.BindLabel(*ok);
  }

  [[nodiscard]] LoweringResult<void> EmitUntargetedIndexes(bool replace_phase) {
    for (const MutationIndexCursor& ic : lowerer_.mut_->index_write_cursors) {
      const std::size_t idx_pos = ic.target_index;
      if (idx_pos >= target_.indexes.size() || !target_.indexes[idx_pos].unique ||
          index_checked_[idx_pos]) {
        continue;
      }
      const BoundIndexMaintenance& maintenance = target_.indexes[idx_pos];
      const ConflictAction idx_action =
          EffectiveConflictAction(conflict_, maintenance.conflict_action);
      if ((idx_action == ConflictAction::Replace) != replace_phase) {
        continue;
      }
      std::optional<Label> skip_index;
      if (auto prepared = EmitInsertIndexProbeKey(maintenance, skip_index); !prepared.has_value()) {
        return prepared;
      }
      if (!replace_phase && idx_action == ConflictAction::Abort) {
        auto marked = lowerer_.ConvertProgramResult(AssumeValue(lowerer_.builder_).MarkMayAbort(),
                                                    "unable to mark untargeted unique index abort");
        if (!marked.has_value()) {
          return marked;
        }
        if (auto checked = lowerer_.Append(CheckUniqueIndexInstruction{
                .cursor = ic.cursor,
                .first_key = AssumeValue(lowerer_.mut_->mutation_index_key_first),
                .key_count = maintenance.key_term_count,
                .ignored_rowid = std::nullopt,
            });
            !checked.has_value()) {
          return checked;
        }
      } else {
        auto ok = lowerer_.CreateLabel();
        if (!ok.has_value()) {
          return std::unexpected(ok.error());
        }
        auto found = lowerer_.ConvertProgramResult(
            AssumeValue(lowerer_.builder_)
                .EmitFindUniqueIndexConflict(ic.cursor,
                                             AssumeValue(lowerer_.mut_->mutation_index_key_first),
                                             std::nullopt, conflict_rowid_reg_, *ok),
            "unable to emit untargeted unique index conflict check");
        if (!found.has_value()) {
          return std::unexpected(found.error());
        }
        if (replace_phase) {
          if (auto del = lowerer_.EmitConflictRowDelete(target_, conflict_rowid_reg_);
              !del.has_value()) {
            return del;
          }
        } else {
          if (auto fail =
                  lowerer_.EmitConstraintFailure(idx_action, "UNIQUE constraint failed", skip_row_);
              !fail.has_value()) {
            return fail;
          }
        }
        if (auto bound = lowerer_.BindLabel(*ok); !bound.has_value()) {
          return bound;
        }
      }
      if (skip_index.has_value()) {
        if (auto bound = lowerer_.BindLabel(*skip_index); !bound.has_value()) {
          return bound;
        }
      }
    }
    return {};
  }

  PlanLowerer& lowerer_;
  const BoundMutationTarget& target_;
  ConflictAction conflict_;
  std::span<const BoundUpsertClause> upserts_;
  std::optional<Label>& skip_row_;
  Label skip_label_;
  RegisterId conflict_rowid_reg_;
  std::vector<std::optional<Label>> clause_labels_;
  std::vector<bool> index_checked_;
  bool any_do_update_emitted_ = false;
  bool rowid_checked_ = false;
};

LoweringResult<void> PlanLowerer::EmitInsertRow(std::optional<Label>& skip_row) {
  const BoundMutationTarget& target = bound_insert_->target();
  const ConflictAction conflict = bound_insert_->conflict_action();
  const auto upserts = bound_insert_->upserts();
  const bool has_upserts = !upserts.empty();
  if (auto resolved = Append(ResolveInsertRowIdInstruction{
          .cursor = AssumeValue(mut_->write_cursor),
          .input = AssumeValue(mut_->insert_rowid_register),
          .output = AssumeValue(mut_->insert_rowid_register),
          .autoinc_max = mut_->autoinc_state_first,
      });
      !resolved.has_value()) {
    return resolved;
  }
  const bool has_generated = !target.generated_columns.empty();
  const bool preapply_affinity = target.strict || has_generated ||
                                 !mut_->index_write_cursors.empty() ||
                                 !target.check_constraints.empty();
  const TableRecordAffinityMode affinity_mode = preapply_affinity
                                                    ? TableRecordAffinityMode::AffinityPreapplied
                                                    : TableRecordAffinityMode::ApplyColumnAffinity;
  // SQLite computes generated columns (and STRICT OP_TypeCheck) right after rowid resolution,
  // before NOT NULL ON CONFLICT REPLACE default substitution, then recomputes after REPLACE.
  if (target.strict && has_generated) {
    if (auto applied =
            EmitMutationValueAffinity(target, AssumeValue(mut_->insert_values_first), true);
        !applied.has_value()) {
      return applied;
    }
    if (auto strict = EmitStrictTypeChecks(target, AssumeValue(mut_->insert_values_first), true);
        !strict.has_value()) {
      return strict;
    }
    if (auto gen = EmitGeneratedColumns(target, AssumeValue(mut_->insert_values_first),
                                        AssumeValue(mut_->insert_rowid_register), false);
        !gen.has_value()) {
      return gen;
    }
  }
  if (auto not_null = EmitNotNullChecks(target, conflict, AssumeValue(mut_->insert_values_first),
                                        false, skip_row, false);
      !not_null.has_value()) {
    return not_null;
  }
  if (preapply_affinity) {
    if (auto applied = EmitMutationValueAffinity(target, AssumeValue(mut_->insert_values_first),
                                                 has_generated);
        !applied.has_value()) {
      return applied;
    }
  }
  if (auto strict =
          EmitStrictTypeChecks(target, AssumeValue(mut_->insert_values_first), has_generated);
      !strict.has_value()) {
    return strict;
  }
  if (has_generated) {
    if (auto gen = EmitGeneratedColumns(target, AssumeValue(mut_->insert_values_first),
                                        AssumeValue(mut_->insert_rowid_register), false);
        !gen.has_value()) {
      return gen;
    }
    if (auto gen_nn = EmitNotNullChecks(target, conflict, AssumeValue(mut_->insert_values_first),
                                        false, skip_row, true);
        !gen_nn.has_value()) {
      return gen_nn;
    }
  }
  if (auto checks = EmitCheckConstraints(target, conflict, AssumeValue(mut_->insert_values_first),
                                         AssumeValue(mut_->insert_rowid_register), false, skip_row);
      !checks.has_value()) {
    return checks;
  }

  UpsertConflictEmitter::Result upsert_probe;
  if (!has_upserts) {
    if (auto unique = EmitUniquenessChecks(target, conflict, AssumeValue(mut_->insert_values_first),
                                           AssumeValue(mut_->insert_rowid_register), std::nullopt,
                                           false, skip_row);
        !unique.has_value()) {
      return unique;
    }
  } else {
    auto emitted = UpsertConflictEmitter::Run(*this, target, conflict, upserts, skip_row);
    if (!emitted.has_value()) {
      return std::unexpected(emitted.error());
    }
    upsert_probe = std::move(*emitted);
  }

  if (auto built = Append(BuildTableRecordInstruction{
          .cursor = AssumeValue(mut_->write_cursor),
          .first_value = AssumeValue(mut_->insert_values_first),
          .value_count = static_cast<std::uint32_t>(target.columns.size()),
          .output = AssumeValue(mut_->insert_record_register),
          .affinity_mode = affinity_mode,
      });
      !built.has_value()) {
    return built;
  }
  if (const std::optional<RegisterId> autoinc_max = mut_->autoinc_state_first;
      autoinc_max.has_value()) {
    if (auto updated = Append(UpdateAutoIncrementMaxInstruction{
            .max_register = *autoinc_max,
            .candidate_rowid = AssumeValue(mut_->insert_rowid_register),
        });
        !updated.has_value()) {
      return updated;
    }
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated =
            EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                     MutationIndexValueRegisters{
                                         .first_values = AssumeValue(mut_->insert_values_first),
                                         .rowid = AssumeValue(mut_->insert_rowid_register),
                                     },
                                     true);
        !mutated.has_value()) {
      return mutated;
    }
  }
  if (auto inserted = Append(InsertTableInstruction{
          .cursor = AssumeValue(mut_->write_cursor),
          .rowid = AssumeValue(mut_->insert_rowid_register),
          .record = AssumeValue(mut_->insert_record_register),
      });
      !inserted.has_value()) {
    return inserted;
  }
  if (upsert_probe.any_do_update_emitted) {
    const Label skip_label = AssumeValue(skip_row);
    if (auto jumped = EmitJump(skip_label); !jumped.has_value()) {
      return jumped;
    }
    for (std::size_t ci = 0U; ci < upsert_probe.clause_labels.size(); ++ci) {
      const std::optional<Label> entry = upsert_probe.clause_labels[ci];
      if (!entry.has_value()) {
        continue;
      }
      if (auto emitted =
              EmitUpsertDoUpdateHandler(target, upserts[ci],
                                        UpsertHandlerLabels{
                                            .entry = *entry,
                                            .skip_row = skip_label,
                                            .insert_preapply_affinity = preapply_affinity,
                                        });
          !emitted.has_value()) {
        return emitted;
      }
    }
  }
  return {};
}

}  // namespace modern_sqlite::lowering_detail
