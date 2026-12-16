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
      return std::unexpected(std::move(affected.error()));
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
        return std::unexpected(std::move(field.error()));
      }
      read_desc.fields.push_back(*field);
    }
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(read_desc)),
                                       "unable to add conflict read cursor descriptor");
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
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
      return std::unexpected(std::move(added.error()));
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
        return std::unexpected(std::move(constant.error()));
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
    return std::unexpected(std::move(added.error()));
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
    return std::unexpected(std::move(cursor.error()));
  }
  mut_->sequence_write_cursor = *cursor;
  auto name_const = AddConstant(SqlValue::Text(Utf8View{target.table_name}));
  if (!name_const.has_value()) {
    return std::unexpected(std::move(name_const.error()));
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
    return std::unexpected(std::move(binary.error()));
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
    return std::unexpected(std::move(relation.error()));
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
    return std::unexpected(std::move(cursor.error()));
  }
  mut_->insert_source_cursor = *cursor;
  return {};
}

LoweringResult<Label> PlanLowerer::EnsureSkipRowLabel(std::optional<Label>& skip_row) {
  if (!skip_row.has_value()) {
    auto created = CreateLabel();
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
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
      return std::unexpected(std::move(target.error()));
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
    return std::unexpected(std::move(msg_const.error()));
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
          return std::unexpected(std::move(ok.error()));
        }
        auto jumped = ConvertProgramResult(
            AssumeValue(builder_).EmitJumpIf(col_reg, JumpCondition::IfNotNull, *ok),
            "unable to emit NOT NULL REPLACE jump");
        if (!jumped.has_value()) {
          return std::unexpected(std::move(jumped.error()));
        }
        if (column.default_expression.has_value()) {
          if (auto emitted = EmitExpression(*column.default_expression, col_reg);
              !emitted.has_value()) {
            return emitted;
          }
        } else if (column.default_value != nullptr) {
          auto constant = AddConstant(column.default_value->Clone());
          if (!constant.has_value()) {
            return std::unexpected(std::move(constant.error()));
          }
          if (auto loaded =
                  Append(LoadConstantInstruction{.constant = *constant, .output = col_reg});
              !loaded.has_value()) {
            return loaded;
          }
        } else {
          auto null_const = EnsureNullConstant();
          if (!null_const.has_value()) {
            return std::unexpected(std::move(null_const.error()));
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
          return std::unexpected(std::move(target_label.error()));
        }
        auto jumped = ConvertProgramResult(
            AssumeValue(builder_).EmitJumpIf(col_reg, JumpCondition::IfNull, *target_label),
            "unable to emit NOT NULL IGNORE jump");
        if (!jumped.has_value()) {
          return std::unexpected(std::move(jumped.error()));
        }
      } else {
        auto ok = CreateLabel();
        if (!ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        auto jumped = ConvertProgramResult(
            AssumeValue(builder_).EmitJumpIf(col_reg, JumpCondition::IfNotNull, *ok),
            "unable to emit NOT NULL check jump");
        if (!jumped.has_value()) {
          return std::unexpected(std::move(jumped.error()));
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
      return std::unexpected(std::move(result_reg.error()));
    }
    auto ok = CreateLabel();
    if (!ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    auto jumped = ConvertProgramResult(
        AssumeValue(builder_).EmitJumpIf(*result_reg, JumpCondition::IfTrueOrNull, *ok),
        "unable to emit CHECK constraint pass jump");
    if (!jumped.has_value()) {
      return std::unexpected(std::move(jumped.error()));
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
    return std::unexpected(std::move(result_reg.error()));
  }
  auto jumped = ConvertProgramResult(
      AssumeValue(builder_).EmitJumpIf(*result_reg, JumpCondition::IfFalseOrNull, skip_label),
      "unable to emit partial index predicate branch");
  if (!jumped.has_value()) {
    return std::unexpected(std::move(jumped.error()));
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
      return std::unexpected(std::move(label.error()));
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
    return std::unexpected(std::move(key.error()));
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
    return std::unexpected(std::move(done.error()));
  }
  auto sought =
      ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(read_cursor, rowid_register, *done),
                           "unable to emit conflict row seek");
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
    const RegisterId col_reg{row_first.value() + static_cast<std::uint32_t>(col_idx)};
    if (auto read = Append(ReadFieldInstruction{
            .cursor = read_cursor,
            .field = CursorFieldId{static_cast<std::uint32_t>(col_idx)},
            .output = col_reg,
            .missing_value_affinity = target.columns[col_idx].affinity,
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
      return std::unexpected(std::move(ok.error()));
    }
    auto checked = ConvertProgramResult(
        AssumeValue(builder_).EmitCheckRowIdExists(AssumeValue(mut_->write_cursor),
                                                   new_rowid_register, ignored_rowid_register, *ok),
        "unable to emit rowid conflict check");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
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
          return std::unexpected(std::move(label.error()));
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
        return std::unexpected(std::move(key.error()));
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
          return std::unexpected(std::move(ok.error()));
        }
        auto found = ConvertProgramResult(
            AssumeValue(builder_).EmitFindUniqueIndexConflict(
                index_cursor.cursor, AssumeValue(mut_->mutation_index_key_first),
                ignored_rowid_register, *mut_->mutation_conflict_rowid_register, *ok),
            "unable to emit unique index conflict check");
        if (!found.has_value()) {
          return std::unexpected(std::move(found.error()));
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
    return std::unexpected(std::move(null_constant.error()));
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
    return std::unexpected(std::move(null_constant.error()));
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

  auto missing_label = CreateLabel();
  if (!missing_label.has_value()) {
    return std::unexpected(std::move(missing_label.error()));
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = read_cursor}); !opened.has_value()) {
    return opened;
  }
  auto sought =
      ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(
                               read_cursor, conflict_rowid, *missing_label, RowIdSeekMode::Equal),
                           "unable to emit UPSERT conflict row seek");
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
    const RegisterId col_reg{target_row_first.value() + static_cast<std::uint32_t>(col_idx)};
    if (auto read = Append(ReadFieldInstruction{
            .cursor = read_cursor,
            .field = CursorFieldId{static_cast<std::uint32_t>(col_idx)},
            .output = col_reg,
            .missing_value_affinity = target.columns[col_idx].affinity,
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

  const std::span<const BoundUpdateAssignment> assignments = clause.assignments;
  const auto rowid_expr = EffectiveMutationExpression(
      assignments, BoundMutationField{.column = target.rowid_alias, .rowid = true});
  if (rowid_expr.has_value()) {
    if (auto emitted = EmitExpression(*rowid_expr, new_rowid); !emitted.has_value()) {
      return emitted;
    }
    if (auto integer = Append(MustBeIntegerInstruction{.input = new_rowid, .output = new_rowid});
        !integer.has_value()) {
      return integer;
    }
  } else {
    if (auto copied = Append(CopyInstruction{.input = conflict_rowid, .output = new_rowid});
        !copied.has_value()) {
      return copied;
    }
  }
  for (std::size_t col_idx = 0U; col_idx < target.columns.size(); ++col_idx) {
    const BoundMutationColumn& column = target.columns[col_idx];
    const RegisterId dest{new_values_first.value() + static_cast<std::uint32_t>(col_idx)};
    if (column.generated_kind != GeneratedColumnKind::None) {
      auto null_const = EnsureNullConstant();
      if (!null_const.has_value()) {
        return std::unexpected(std::move(null_const.error()));
      }
      if (auto loaded = Append(LoadConstantInstruction{.constant = *null_const, .output = dest});
          !loaded.has_value()) {
        return loaded;
      }
      continue;
    }
    const auto assignment =
        column.rowid_alias
            ? std::nullopt
            : EffectiveMutationExpression(assignments, BoundMutationField{.column = column.column});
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

  // Compute which indexes are affected by this DO UPDATE clause and scope updated_by_statement.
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
      return std::unexpected(std::move(affected.error()));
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
    if (auto gen = EmitGeneratedColumns(target, new_values_first, new_rowid, false);
        !gen.has_value()) {
      return gen;
    }
    if (auto gen_nn = EmitNotNullChecks(target, ConflictAction::Abort, new_values_first, true,
                                        skip_slot, true);
        !gen_nn.has_value()) {
      return gen_nn;
    }
  }
  if (auto checks = EmitCheckConstraints(target, ConflictAction::Abort, new_values_first, new_rowid,
                                         true, skip_slot);
      !checks.has_value()) {
    return checks;
  }
  if (auto unique = EmitUniquenessChecks(target, ConflictAction::Abort, new_values_first, new_rowid,
                                         conflict_rowid, true, skip_slot);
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
                                                    .rowid = new_rowid,
                                                },
                                                true);
        !mutated.has_value()) {
      return mutated;
    }
  }
  if (auto updated = Append(UpdateTableInstruction{
          .cursor = *mut_->write_cursor,
          .old_rowid = conflict_rowid,
          .new_rowid = new_rowid,
          .record = *mut_->insert_record_register,
      });
      !updated.has_value()) {
    return updated;
  }
  if (auto jumped = EmitJump(skip_row); !jumped.has_value()) {
    return jumped;
  }
  if (auto bound = BindLabel(*missing_label); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = read_cursor}); !closed.has_value()) {
    return closed;
  }
  return EmitJump(skip_row);
}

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

  std::vector<std::optional<Label>> upsert_clause_labels;
  bool any_do_update_emitted = false;
  if (!has_upserts) {
    if (auto unique = EmitUniquenessChecks(target, conflict, AssumeValue(mut_->insert_values_first),
                                           AssumeValue(mut_->insert_rowid_register), std::nullopt,
                                           false, skip_row);
        !unique.has_value()) {
      return unique;
    }
  } else {
    auto ensured_skip = EnsureSkipRowLabel(skip_row);
    if (!ensured_skip.has_value()) {
      return std::unexpected(std::move(ensured_skip.error()));
    }
    const Label skip_label = *ensured_skip;
    if (!mut_->mutation_conflict_rowid_register.has_value()) {
      return std::unexpected(InternalFailure("UPSERT conflict rowid register is missing"));
    }
    const RegisterId conflict_rowid_reg = *mut_->mutation_conflict_rowid_register;
    upsert_clause_labels.resize(upserts.size());
    std::optional<std::size_t> catch_all_clause;
    for (std::size_t ci = 0U; ci < upserts.size(); ++ci) {
      if (upserts[ci].target_kind == BoundUpsertTargetKind::CatchAll) {
        catch_all_clause = ci;
        break;
      }
    }
    const auto ensure_clause_label = [&](std::size_t ci) -> LoweringResult<Label> {
      if (!upsert_clause_labels[ci].has_value()) {
        auto lbl = CreateLabel();
        if (!lbl.has_value()) {
          return std::unexpected(std::move(lbl.error()));
        }
        upsert_clause_labels[ci] = *lbl;
        any_do_update_emitted = true;
      }
      return *upsert_clause_labels[ci];
    };
    const auto emit_upsert_hit = [&](std::size_t ci, bool is_rowid) -> LoweringResult<void> {
      if (!upserts[ci].is_do_update) {
        return EmitJump(skip_label);
      }
      if (is_rowid) {
        if (auto copied = Append(CopyInstruction{
                .input = AssumeValue(mut_->insert_rowid_register),
                .output = conflict_rowid_reg,
            });
            !copied.has_value()) {
          return copied;
        }
      }
      auto handler = ensure_clause_label(ci);
      if (!handler.has_value()) {
        return std::unexpected(std::move(handler.error()));
      }
      return EmitJump(*handler);
    };

    const bool rowid_supplied =
        std::ranges::any_of(
            bound_insert_->values(),
            [](const BoundInsertValue& v) noexcept { return v.effective && v.target.rowid; }) ||
        std::ranges::any_of(
            bound_insert_->target_fields(),
            [](const BoundInsertTargetField& f) noexcept { return f.effective && f.target.rowid; });
    bool rowid_checked = !rowid_supplied;
    std::vector<bool> index_checked(target.indexes.size(), false);

    const auto find_index_cursor = [&](std::size_t target_idx) -> const MutationIndexCursor* {
      for (const MutationIndexCursor& ic : mut_->index_write_cursors) {
        if (ic.target_index == target_idx) {
          return &ic;
        }
      }
      return nullptr;
    };

    const auto emit_probe_rowid_for_clause = [&](std::size_t ci) -> LoweringResult<void> {
      auto ok = CreateLabel();
      if (!ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      auto checked =
          ConvertProgramResult(AssumeValue(builder_).EmitCheckRowIdExists(
                                   AssumeValue(mut_->write_cursor),
                                   AssumeValue(mut_->insert_rowid_register), std::nullopt, *ok),
                               "unable to emit UPSERT rowid conflict probe");
      if (!checked.has_value()) {
        return std::unexpected(std::move(checked.error()));
      }
      if (auto hit = emit_upsert_hit(ci, true); !hit.has_value()) {
        return hit;
      }
      return BindLabel(*ok);
    };

    const auto emit_probe_index_for_clause = [&](std::size_t idx_pos,
                                                 std::size_t ci) -> LoweringResult<void> {
      const MutationIndexCursor* ic = find_index_cursor(idx_pos);
      if (ic == nullptr || idx_pos >= target.indexes.size()) {
        return std::unexpected(InternalFailure("UPSERT index cursor metadata is incomplete"));
      }
      const BoundIndexMaintenance& maintenance = target.indexes[idx_pos];
      std::optional<Label> skip_index;
      if (maintenance.partial_predicate.has_value()) {
        auto lbl = CreateLabel();
        if (!lbl.has_value()) {
          return std::unexpected(std::move(lbl.error()));
        }
        skip_index = *lbl;
        if (auto guard = EmitPartialIndexGuard(
                target, *maintenance.partial_predicate, AssumeValue(mut_->insert_values_first),
                AssumeValue(mut_->insert_rowid_register), *skip_index);
            !guard.has_value()) {
          return guard;
        }
      }
      auto key = EmitMutationIndexKey(target, maintenance,
                                      MutationIndexValueRegisters{
                                          .first_values = AssumeValue(mut_->insert_values_first),
                                          .rowid = AssumeValue(mut_->insert_rowid_register),
                                      });
      if (!key.has_value()) {
        return std::unexpected(std::move(key.error()));
      }
      auto ok = CreateLabel();
      if (!ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      auto found = ConvertProgramResult(AssumeValue(builder_).EmitFindUniqueIndexConflict(
                                            ic->cursor, AssumeValue(mut_->mutation_index_key_first),
                                            std::nullopt, conflict_rowid_reg, *ok),
                                        "unable to emit UPSERT unique index conflict probe");
      if (!found.has_value()) {
        return std::unexpected(std::move(found.error()));
      }
      if (auto hit = emit_upsert_hit(ci, false); !hit.has_value()) {
        return hit;
      }
      if (auto bound = BindLabel(*ok); !bound.has_value()) {
        return bound;
      }
      if (skip_index.has_value()) {
        if (auto bound = BindLabel(*skip_index); !bound.has_value()) {
          return bound;
        }
      }
      return {};
    };

    // Phase 1: Probe explicitly targeted ON CONFLICT clauses in statement order.
    for (std::size_t ci = 0U; ci < upserts.size(); ++ci) {
      const BoundUpsertClause& clause = upserts[ci];
      if (clause.target_kind == BoundUpsertTargetKind::CatchAll) {
        break;
      }
      if (clause.target_kind == BoundUpsertTargetKind::RowId) {
        if (rowid_checked) {
          continue;
        }
        rowid_checked = true;
        if (auto probed = emit_probe_rowid_for_clause(ci); !probed.has_value()) {
          return probed;
        }
      } else if (clause.target_kind == BoundUpsertTargetKind::Index &&
                 clause.target_index.has_value()) {
        const std::size_t idx_pos = *clause.target_index;
        if (idx_pos >= target.indexes.size() || index_checked[idx_pos]) {
          continue;
        }
        index_checked[idx_pos] = true;
        if (auto probed = emit_probe_index_for_clause(idx_pos, ci); !probed.has_value()) {
          return probed;
        }
      }
    }

    // Phase 2: Probe any remaining untargeted constraints.
    if (catch_all_clause.has_value()) {
      if (!rowid_checked) {
        rowid_checked = true;
        if (auto probed = emit_probe_rowid_for_clause(*catch_all_clause); !probed.has_value()) {
          return probed;
        }
      }
      for (const MutationIndexCursor& ic : mut_->index_write_cursors) {
        const std::size_t idx_pos = ic.target_index;
        if (idx_pos >= target.indexes.size() || !target.indexes[idx_pos].unique ||
            index_checked[idx_pos]) {
          continue;
        }
        index_checked[idx_pos] = true;
        if (auto probed = emit_probe_index_for_clause(idx_pos, *catch_all_clause);
            !probed.has_value()) {
          return probed;
        }
      }
    } else {
      const ConflictAction rowid_action =
          EffectiveConflictAction(conflict, target.rowid_primary_key_conflict);
      const auto emit_untargeted_rowid = [&](bool replace_phase) -> LoweringResult<void> {
        if (rowid_checked || (rowid_action == ConflictAction::Replace) != replace_phase) {
          return {};
        }
        if (!replace_phase && rowid_action == ConflictAction::Abort) {
          auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                             "unable to mark untargeted rowid abort");
          if (!marked.has_value()) {
            return marked;
          }
          if (target.indexes.empty() && !target.autoincrement) {
            return {};
          }
          return Append(CheckInsertRowIdInstruction{
              .cursor = AssumeValue(mut_->write_cursor),
              .rowid = AssumeValue(mut_->insert_rowid_register),
          });
        }
        auto ok = CreateLabel();
        if (!ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        auto checked =
            ConvertProgramResult(AssumeValue(builder_).EmitCheckRowIdExists(
                                     AssumeValue(mut_->write_cursor),
                                     AssumeValue(mut_->insert_rowid_register), std::nullopt, *ok),
                                 "unable to emit untargeted rowid conflict check");
        if (!checked.has_value()) {
          return std::unexpected(std::move(checked.error()));
        }
        if (replace_phase) {
          if (auto del = EmitConflictRowDelete(target, AssumeValue(mut_->insert_rowid_register));
              !del.has_value()) {
            return del;
          }
        } else {
          if (auto fail = EmitConstraintFailure(rowid_action, "UNIQUE constraint failed", skip_row);
              !fail.has_value()) {
            return fail;
          }
        }
        return BindLabel(*ok);
      };
      const auto emit_untargeted_indexes = [&](bool replace_phase) -> LoweringResult<void> {
        for (const MutationIndexCursor& ic : mut_->index_write_cursors) {
          const std::size_t idx_pos = ic.target_index;
          if (idx_pos >= target.indexes.size() || !target.indexes[idx_pos].unique ||
              index_checked[idx_pos]) {
            continue;
          }
          const BoundIndexMaintenance& maintenance = target.indexes[idx_pos];
          const ConflictAction idx_action =
              EffectiveConflictAction(conflict, maintenance.conflict_action);
          if ((idx_action == ConflictAction::Replace) != replace_phase) {
            continue;
          }
          std::optional<Label> skip_index;
          if (maintenance.partial_predicate.has_value()) {
            auto lbl = CreateLabel();
            if (!lbl.has_value()) {
              return std::unexpected(std::move(lbl.error()));
            }
            skip_index = *lbl;
            if (auto guard = EmitPartialIndexGuard(
                    target, *maintenance.partial_predicate, AssumeValue(mut_->insert_values_first),
                    AssumeValue(mut_->insert_rowid_register), *skip_index);
                !guard.has_value()) {
              return guard;
            }
          }
          auto key =
              EmitMutationIndexKey(target, maintenance,
                                   MutationIndexValueRegisters{
                                       .first_values = AssumeValue(mut_->insert_values_first),
                                       .rowid = AssumeValue(mut_->insert_rowid_register),
                                   });
          if (!key.has_value()) {
            return std::unexpected(std::move(key.error()));
          }
          if (!replace_phase && idx_action == ConflictAction::Abort) {
            auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                               "unable to mark untargeted unique index abort");
            if (!marked.has_value()) {
              return marked;
            }
            if (auto checked = Append(CheckUniqueIndexInstruction{
                    .cursor = ic.cursor,
                    .first_key = AssumeValue(mut_->mutation_index_key_first),
                    .key_count = maintenance.key_term_count,
                    .ignored_rowid = std::nullopt,
                });
                !checked.has_value()) {
              return checked;
            }
          } else {
            auto ok = CreateLabel();
            if (!ok.has_value()) {
              return std::unexpected(std::move(ok.error()));
            }
            auto found =
                ConvertProgramResult(AssumeValue(builder_).EmitFindUniqueIndexConflict(
                                         ic.cursor, AssumeValue(mut_->mutation_index_key_first),
                                         std::nullopt, conflict_rowid_reg, *ok),
                                     "unable to emit untargeted unique index conflict check");
            if (!found.has_value()) {
              return std::unexpected(std::move(found.error()));
            }
            if (replace_phase) {
              if (auto del = EmitConflictRowDelete(target, conflict_rowid_reg); !del.has_value()) {
                return del;
              }
            } else {
              if (auto fail =
                      EmitConstraintFailure(idx_action, "UNIQUE constraint failed", skip_row);
                  !fail.has_value()) {
                return fail;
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
      if (auto r = emit_untargeted_rowid(false); !r.has_value()) {
        return r;
      }
      if (auto r = emit_untargeted_indexes(false); !r.has_value()) {
        return r;
      }
      if (auto r = emit_untargeted_indexes(true); !r.has_value()) {
        return r;
      }
      if (auto r = emit_untargeted_rowid(true); !r.has_value()) {
        return r;
      }
    }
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
  if (mut_->autoinc_state_first.has_value()) {
    if (auto updated = Append(UpdateAutoIncrementMaxInstruction{
            .max_register = *mut_->autoinc_state_first,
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
  if (any_do_update_emitted) {
    const Label skip_label = AssumeValue(skip_row);
    if (auto jumped = EmitJump(skip_label); !jumped.has_value()) {
      return jumped;
    }
    for (std::size_t ci = 0U; ci < upsert_clause_labels.size(); ++ci) {
      if (!upsert_clause_labels[ci].has_value()) {
        continue;
      }
      if (auto emitted =
              EmitUpsertDoUpdateHandler(target, upserts[ci],
                                        UpsertHandlerLabels{
                                            .entry = *upsert_clause_labels[ci],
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
