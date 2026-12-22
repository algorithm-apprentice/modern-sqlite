#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<BytecodeProgram> PlanLowerer::RunMutation() {
  const auto* insert = std::get_if<PhysicalInsertMutation>(&mutation_plan_->payload());
  if (insert != nullptr) {
    return RunInsert(*insert);
  }
  const auto* delete_plan = std::get_if<PhysicalDeleteMutation>(&mutation_plan_->payload());
  if (delete_plan != nullptr) {
    return RunDelete(*delete_plan);
  }
  const auto* update = std::get_if<PhysicalUpdateMutation>(&mutation_plan_->payload());
  if (update != nullptr) {
    return RunUpdate(*update);
  }
  const auto* create = std::get_if<PhysicalCreateTableMutation>(&mutation_plan_->payload());
  if (create != nullptr) {
    return RunCreateTable(*create);
  }
  const auto* create_index = std::get_if<PhysicalCreateIndexMutation>(&mutation_plan_->payload());
  if (create_index != nullptr) {
    return RunCreateIndex(*create_index);
  }
  const auto* schema_ddl = std::get_if<PhysicalSchemaDdlMutation>(&mutation_plan_->payload());
  if (schema_ddl != nullptr) {
    return RunSchemaDdl(*schema_ddl);
  }
  const auto* analyze = std::get_if<PhysicalAnalyzeMutation>(&mutation_plan_->payload());
  if (analyze != nullptr) {
    return RunAnalyze(*analyze);
  }
  return std::unexpected(UnsupportedFailure("physical mutation plan is not implemented"));
}

LoweringResult<BytecodeProgram> PlanLowerer::RunInsert(const PhysicalInsertMutation& insert) {
  if (bound_insert_ == nullptr ||
      !std::holds_alternative<LogicalInsertMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical INSERT plan has inconsistent ownership"));
  }
  if (bound_insert_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound INSERT does not retain a catalog"));
  }
  if (auto layout = BuildInsertRegisterLayout(); !layout.has_value()) {
    return std::unexpected(layout.error());
  }
  if (auto queries = PrepareMutationQueries(); !queries.has_value()) {
    return std::unexpected(queries.error());
  }

  const CatalogVersion version = bound_insert_->required_catalog_version();
  if (auto created = CreateStatementBuilder(version); !created.has_value()) {
    return std::unexpected(created.error());
  }

  const ProgramRollbackMode rollback_mode = insert.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  const BoundMutationTarget& target = bound_insert_->target();
  const ConflictAction conflict = bound_insert_->conflict_action();
  const auto upserts = bound_insert_->upserts();
  const bool has_do_update = std::ranges::any_of(
      upserts, [](const BoundUpsertClause& clause) noexcept { return clause.is_do_update; });
  const bool has_replace = HasAnyReplaceConflict(target, conflict, true);
  const bool multi_write =
      bound_insert_->source_query().has_value() || target.autoincrement || has_replace;
  const bool may_abort =
      multi_write || has_do_update || target.strict || !target.generated_columns.empty() ||
      EffectiveConflictAction(conflict, target.rowid_primary_key_conflict) == ConflictAction::Abort;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::Insert, ProgramTransactionAccess::Write, rollback_mode,
          BuildMutationResultMetadata(target, bound_insert_->catalog(), true),
          ProgramWriteEffects{
              .multi_write = multi_write,
              .may_abort = may_abort,
          }),
      "unable to set INSERT execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(metadata.error());
  }
  if (auto constants = AddBoundConstants(); !constants.has_value()) {
    return std::unexpected(constants.error());
  }
  if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
    return std::unexpected(symbols.error());
  }
  if (auto cursor = AddMutationWriteCursorDescriptor(bound_insert_->target(),
                                                     &mut_->insert_default_constants);
      !cursor.has_value()) {
    return std::unexpected(cursor.error());
  }
  if (auto indexes = AddMutationIndexWriteCursorDescriptors(bound_insert_->target());
      !indexes.has_value()) {
    return std::unexpected(indexes.error());
  }
  if (has_do_update) {
    if (auto upsert_rc = AddUpsertReadCursorDescriptor(target, *bound_insert_->catalog());
        !upsert_rc.has_value()) {
      return std::unexpected(upsert_rc.error());
    }
  }
  if (has_replace) {
    if (auto cd = AddConflictDeleteDescriptor(target); !cd.has_value()) {
      return std::unexpected(cd.error());
    }
  }
  if (auto autoinc = AddAutoIncrementDescriptor(target); !autoinc.has_value()) {
    return std::unexpected(autoinc.error());
  }
  if (auto insert_src = AddInsertSourceDescriptors(); !insert_src.has_value()) {
    return std::unexpected(insert_src.error());
  }
  auto initialization = BeginInvocationValueInitialization();
  if (!initialization.has_value()) {
    return std::unexpected(initialization.error());
  }
  if (auto emitted = EmitInsert(); !emitted.has_value()) {
    return std::unexpected(emitted.error());
  }
  if (auto bodies = EmitSubqueryBodies(); !bodies.has_value()) {
    return std::unexpected(bodies.error());
  }
  if (auto caches = EmitInvocationValueInitialization(*initialization); !caches.has_value()) {
    return std::unexpected(caches.error());
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered INSERT bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return std::move(*built);
}

LoweringResult<BytecodeProgram> PlanLowerer::RunDelete(const PhysicalDeleteMutation& delete_plan) {
  if (bound_delete_ == nullptr ||
      !std::holds_alternative<LogicalDeleteMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical DELETE plan has inconsistent ownership"));
  }
  if (bound_delete_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound DELETE does not retain a catalog"));
  }
  if (auto layout = BuildDeleteRegisterLayout(delete_plan); !layout.has_value()) {
    return std::unexpected(layout.error());
  }
  if (auto queries = PrepareMutationQueries(); !queries.has_value()) {
    return std::unexpected(queries.error());
  }

  const CatalogVersion version = bound_delete_->required_catalog_version();
  if (auto created = CreateStatementBuilder(version); !created.has_value()) {
    return std::unexpected(created.error());
  }

  const ProgramRollbackMode rollback_mode =
      delete_plan.atomicity == MutationAtomicity::StatementScope
          ? ProgramRollbackMode::StatementScope
          : ProgramRollbackMode::TransactionScope;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::Delete, ProgramTransactionAccess::Write, rollback_mode,
          BuildMutationResultMetadata(bound_delete_->target(), bound_delete_->catalog(), false),
          ProgramWriteEffects{
              .multi_write = delete_plan.access.kind == MutationAccessKind::TableScan ||
                             delete_plan.access.kind == MutationAccessKind::RowIdRange,
          }),
      "unable to set DELETE execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(metadata.error());
  }
  if (auto constants = AddBoundConstants(); !constants.has_value()) {
    return std::unexpected(constants.error());
  }
  if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
    return std::unexpected(symbols.error());
  }
  if (delete_plan.access.kind != MutationAccessKind::Empty) {
    if (auto read_cursor =
            AddMutationReadCursorDescriptor(bound_delete_->target(), *bound_delete_->catalog());
        !read_cursor.has_value()) {
      return std::unexpected(read_cursor.error());
    }
    if (delete_plan.access.kind == MutationAccessKind::RowIdLookup ||
        delete_plan.collect_original_rowids) {
      if (auto write_cursor = AddMutationWriteCursorDescriptor(bound_delete_->target(), nullptr);
          !write_cursor.has_value()) {
        return std::unexpected(write_cursor.error());
      }
    }
    if (auto indexes = AddMutationIndexWriteCursorDescriptors(bound_delete_->target());
        !indexes.has_value()) {
      return std::unexpected(indexes.error());
    }
  }
  auto initialization = BeginInvocationValueInitialization();
  if (!initialization.has_value()) {
    return std::unexpected(initialization.error());
  }
  if (auto emitted = EmitDelete(delete_plan); !emitted.has_value()) {
    return std::unexpected(emitted.error());
  }
  if (auto bodies = EmitSubqueryBodies(); !bodies.has_value()) {
    return std::unexpected(bodies.error());
  }
  if (auto caches = EmitInvocationValueInitialization(*initialization); !caches.has_value()) {
    return std::unexpected(caches.error());
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered DELETE bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return std::move(*built);
}

LoweringResult<BytecodeProgram> PlanLowerer::RunUpdate(const PhysicalUpdateMutation& update) {
  if (bound_update_ == nullptr ||
      !std::holds_alternative<LogicalUpdateMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical UPDATE plan has inconsistent ownership"));
  }
  if (bound_update_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound UPDATE does not retain a catalog"));
  }
  if (auto layout = BuildUpdateRegisterLayout(update); !layout.has_value()) {
    return std::unexpected(layout.error());
  }
  if (auto queries = PrepareMutationQueries(); !queries.has_value()) {
    return std::unexpected(queries.error());
  }

  const CatalogVersion version = bound_update_->required_catalog_version();
  if (auto created = CreateStatementBuilder(version); !created.has_value()) {
    return std::unexpected(created.error());
  }

  const ProgramRollbackMode rollback_mode = update.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  auto update_replace = HasUpdateReplaceConflict(bound_update_->target(), *bound_update_);
  if (!update_replace.has_value()) {
    return std::unexpected(update_replace.error());
  }
  const bool has_replace = update.access.kind != MutationAccessKind::Empty && *update_replace;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::Update, ProgramTransactionAccess::Write, rollback_mode,
          BuildMutationResultMetadata(bound_update_->target(), bound_update_->catalog(), false),
          ProgramWriteEffects{
              .multi_write = update.access.kind == MutationAccessKind::TableScan ||
                             update.access.kind == MutationAccessKind::RowIdRange || has_replace,
              .may_abort = update.access.kind != MutationAccessKind::Empty &&
                           (bound_update_->changes_rowid() || has_replace ||
                            bound_update_->target().strict ||
                            !bound_update_->target().generated_columns.empty() ||
                            !bound_update_->target().check_constraints.empty()),
          }),
      "unable to set UPDATE execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(metadata.error());
  }
  if (auto constants = AddBoundConstants(); !constants.has_value()) {
    return std::unexpected(constants.error());
  }
  if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
    return std::unexpected(symbols.error());
  }
  if (update.access.kind != MutationAccessKind::Empty) {
    if (auto read_cursor =
            AddMutationReadCursorDescriptor(bound_update_->target(), *bound_update_->catalog());
        !read_cursor.has_value()) {
      return std::unexpected(read_cursor.error());
    }
    if (auto write_cursor = AddMutationWriteCursorDescriptor(bound_update_->target(), nullptr);
        !write_cursor.has_value()) {
      return std::unexpected(write_cursor.error());
    }
    if (auto indexes = AddMutationIndexWriteCursorDescriptors(bound_update_->target(),
                                                              bound_update_, has_replace);
        !indexes.has_value()) {
      return std::unexpected(indexes.error());
    }
    if (has_replace) {
      if (auto cd = AddConflictDeleteDescriptor(bound_update_->target()); !cd.has_value()) {
        return std::unexpected(cd.error());
      }
    }
  }
  auto initialization = BeginInvocationValueInitialization();
  if (!initialization.has_value()) {
    return std::unexpected(initialization.error());
  }
  if (auto emitted = EmitUpdate(update); !emitted.has_value()) {
    return std::unexpected(emitted.error());
  }
  if (auto bodies = EmitSubqueryBodies(); !bodies.has_value()) {
    return std::unexpected(bodies.error());
  }
  if (auto caches = EmitInvocationValueInitialization(*initialization); !caches.has_value()) {
    return std::unexpected(caches.error());
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered UPDATE bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return std::move(*built);
}

LoweringResult<void> PlanLowerer::EmitMutationPredicates(
    std::span<const BoundExpressionId> predicates, Label rejected) {
  for (const BoundExpressionId predicate : predicates) {
    if (auto emitted = EmitPredicate(predicate, rejected); !emitted.has_value()) {
      return emitted;
    }
  }
  return {};
}

bool PlanLowerer::TryCollectMutationExpressionColumns(std::span<const BoundExpressionId> roots,
                                                      std::vector<std::uint8_t>& required) const {
  required.assign(source_columns_.size(), 0U);
  std::vector<BoundExpressionId> work;
  work.reserve(roots.size() * 4U);
  for (const BoundExpressionId root : roots) {
    work.push_back(root);
  }
  while (!work.empty()) {
    const BoundExpressionId id = work.back();
    work.pop_back();
    if (id.value() >= expressions_.size()) {
      return false;
    }
    bool ok = true;
    std::visit(
        [&](const auto& payload) {
          using T = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<T, BoundLiteralExpression> ||
                        std::is_same_v<T, BoundRowIdExpression> ||
                        std::is_same_v<T, BoundParameterExpression> ||
                        std::is_same_v<T, BoundLiteralTokenExpression> ||
                        std::is_same_v<T, BoundCurrentTimeExpression>) {
            return;
          } else if constexpr (std::is_same_v<T, BoundColumnExpression>) {
            if (payload.column.value() >= required.size()) {
              ok = false;
              return;
            }
            required[payload.column.value()] = 1U;
          } else if constexpr (std::is_same_v<T, BoundUnaryExpression> ||
                               std::is_same_v<T, BoundTruthTestExpression> ||
                               std::is_same_v<T, BoundLikelihoodExpression> ||
                               std::is_same_v<T, BoundCollateExpression> ||
                               std::is_same_v<T, BoundCastExpression> ||
                               std::is_same_v<T, BoundAffinityExpression>) {
            work.push_back(payload.operand);
          } else if constexpr (std::is_same_v<T, BoundBinaryExpression> ||
                               std::is_same_v<T, BoundComparisonExpression>) {
            work.push_back(payload.left);
            work.push_back(payload.right);
          } else if constexpr (std::is_same_v<T, BoundBetweenExpression>) {
            work.push_back(payload.operand);
            work.push_back(payload.low);
            work.push_back(payload.high);
          } else if constexpr (std::is_same_v<T, BoundScalarCallExpression> ||
                               std::is_same_v<T, BoundCoalesceExpression> ||
                               std::is_same_v<T, BoundConditionalExpression>) {
            for (const BoundExpressionId arg : payload.arguments) {
              work.push_back(arg);
            }
          } else if constexpr (std::is_same_v<T, BoundCaseExpression>) {
            work.push_back(payload.base);
            for (const BoundCaseBranch& br : payload.branches) {
              work.push_back(br.when);
              work.push_back(br.then);
            }
            if (payload.else_expression.has_value()) {
              work.push_back(*payload.else_expression);
            }
          } else if constexpr (std::is_same_v<T, BoundInExpression>) {
            if (payload.query.has_value()) {
              ok = false;
              return;
            }
            work.push_back(payload.operand);
            for (const BoundExpressionId val : payload.values) {
              work.push_back(val);
            }
          } else {
            ok = false;
          }
        },
        expressions_[id.value()].payload);
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool PlanLowerer::TryComputeRequiredDeleteColumns(std::span<const BoundExpressionId> residuals,
                                                  std::vector<std::uint8_t>& required) const {
  if (bound_delete_ == nullptr || bound_delete_->target().has_virtual_columns) {
    return false;
  }
  if (!TryCollectMutationExpressionColumns(residuals, required)) {
    return false;
  }
  for (const BoundIndexMaintenance& maintenance : bound_delete_->target().indexes) {
    if (maintenance.partial_predicate.has_value()) {
      return false;
    }
    for (const BoundIndexTerm& term : maintenance.terms) {
      if (term.expression.has_value()) {
        return false;
      }
      if (term.column.has_value()) {
        const ColumnId term_col = *term.column;
        bool matched_col = false;
        for (std::size_t col_idx = 0U; col_idx < source_columns_.size(); ++col_idx) {
          if (source_columns_[col_idx].catalog_column == term_col) {
            required[col_idx] = 1U;
            matched_col = true;
            break;
          }
        }
        if (!matched_col) {
          return false;
        }
      }
    }
  }
  return true;
}

bool PlanLowerer::TryComputeRequiredUpdateColumns(std::span<const BoundExpressionId> residuals,
                                                  std::vector<std::uint8_t>& required) const {
  if (bound_update_ == nullptr || bound_update_->target().has_virtual_columns) {
    return false;
  }
  const BoundMutationTarget& target = bound_update_->target();
  const auto assignments = bound_update_->assignments();
  std::vector<BoundExpressionId> roots;
  roots.reserve(residuals.size() + assignments.size() + 1U);
  for (const BoundExpressionId pred : residuals) {
    roots.push_back(pred);
  }
  if (const auto rowid_expr = EffectiveMutationExpression(
          assignments, BoundMutationField{.column = target.rowid_alias, .rowid = true});
      rowid_expr.has_value()) {
    roots.push_back(*rowid_expr);
  }
  std::vector<std::uint8_t> assigned_target_col(target.columns.size(), 0U);
  for (std::size_t idx = 0U; idx < target.columns.size(); ++idx) {
    const BoundMutationColumn& col = target.columns[idx];
    if (col.generated_kind != GeneratedColumnKind::None || col.rowid_alias) {
      continue;
    }
    if (const auto expr =
            EffectiveMutationExpression(assignments, BoundMutationField{.column = col.column});
        expr.has_value()) {
      roots.push_back(*expr);
      assigned_target_col[idx] = 1U;
    }
  }
  if (!TryCollectMutationExpressionColumns(roots, required)) {
    return false;
  }
  const auto mark_catalog_column = [&](ColumnId col_id) -> bool {
    for (std::size_t col_idx = 0U; col_idx < source_columns_.size(); ++col_idx) {
      if (source_columns_[col_idx].catalog_column == col_id) {
        required[col_idx] = 1U;
        return true;
      }
    }
    return false;
  };
  for (std::size_t idx = 0U; idx < target.columns.size(); ++idx) {
    const BoundMutationColumn& col = target.columns[idx];
    if (col.generated_kind != GeneratedColumnKind::None || col.rowid_alias ||
        assigned_target_col[idx] != 0U) {
      continue;
    }
    if (!mark_catalog_column(col.column)) {
      return false;
    }
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (!index_cursor.updated_by_statement) {
      continue;
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (maintenance.partial_predicate.has_value()) {
      return false;
    }
    for (const BoundIndexTerm& term : maintenance.terms) {
      if (term.expression.has_value()) {
        return false;
      }
      if (term.column.has_value()) {
        const std::optional<std::uint32_t> target_idx = TargetColumnIndex(target, *term.column);
        if (!target_idx.has_value()) {
          return false;
        }
        if (!target.columns[*target_idx].rowid_alias && !mark_catalog_column(*term.column)) {
          return false;
        }
      }
    }
  }
  return true;
}

LoweringResult<void> PlanLowerer::SnapshotMutationRow(
    bool close_cursor, const std::vector<std::uint8_t>* required_columns) {
  if (!read_registers_->cursor.has_value() || !source_rowid_register_.has_value() ||
      source_snapshot_registers_.size() != source_columns_.size() ||
      source_field_real_affinity_.size() != source_snapshot_registers_.size()) {
    return std::unexpected(InternalFailure("mutation source snapshot metadata is incomplete"));
  }
  if (auto rowid = Append(ReadRowIdInstruction{
          .cursor = AssumeValue(read_registers_->cursor),
          .output = AssumeValue(source_rowid_register_),
      });
      !rowid.has_value()) {
    return rowid;
  }
  const BoundMutationTarget* active_target =
      bound_update_ != nullptr ? &bound_update_->target()
                               : (bound_delete_ != nullptr ? &bound_delete_->target() : nullptr);
  const std::optional<ColumnId> rowid_alias_col =
      (active_target != nullptr && active_target->rowid_alias.has_value() &&
       active_target->rowid_alias->value < active_target->columns.size())
          ? std::optional<ColumnId>{active_target->columns[active_target->rowid_alias->value]
                                        .column}
          : std::nullopt;
  const bool use_filter = required_columns != nullptr &&
                          required_columns->size() == source_snapshot_registers_.size() &&
                          (active_target == nullptr || !active_target->has_virtual_columns);
  for (std::size_t index = 0; index < source_snapshot_registers_.size(); ++index) {
    if (use_filter && (*required_columns)[index] == 0U) {
      continue;
    }
    const RegisterId destination = source_snapshot_registers_[index];
    if (rowid_alias_col.has_value() && source_columns_[index].catalog_column == *rowid_alias_col &&
        !source_field_real_affinity_[index]) {
      if (auto copied = Append(CopyInstruction{
              .input = AssumeValue(source_rowid_register_),
              .output = destination,
          });
          !copied.has_value()) {
        return copied;
      }
      continue;
    }
    if (auto field = Append(ReadFieldInstruction{
            .cursor = AssumeValue(read_registers_->cursor),
            .field = CursorFieldId{static_cast<std::uint32_t>(index)},
            .output = destination,
        });
        !field.has_value()) {
      return field;
    }
  }
  if (!use_filter && active_target != nullptr && active_target->has_virtual_columns &&
      !active_target->generated_columns.empty() && !source_snapshot_registers_.empty()) {
    for (std::size_t index = 0; index < source_snapshot_registers_.size(); ++index) {
      if (source_field_real_affinity_[index] && index < active_target->columns.size() &&
          active_target->columns[index].generated_kind != GeneratedColumnKind::Virtual) {
        const RegisterId destination = source_snapshot_registers_[index];
        if (auto real =
                Append(RealAffinityInstruction{.input = destination, .output = destination});
            !real.has_value()) {
          return real;
        }
      }
    }
    if (auto gen = EmitGeneratedColumns(*active_target, source_snapshot_registers_.front(),
                                        AssumeValue(source_rowid_register_), true);
        !gen.has_value()) {
      return gen;
    }
  }
  if (close_cursor) {
    return Append(CloseCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDeletePoint() {
  if (!mut_->write_cursor.has_value() || !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("DELETE point mutation resources are incomplete"));
  }
  const BoundMutationTarget& target = bound_delete_->target();
  if (mut_->index_write_cursors.size() != target.indexes.size()) {
    return std::unexpected(InternalFailure("DELETE index cursor metadata is incomplete"));
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (index_cursor.target_index >= target.indexes.size()) {
      return std::unexpected(InternalFailure("DELETE index cursor metadata is incomplete"));
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated = EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                                MutationIndexValueRegisters{
                                                    .first_values = std::nullopt,
                                                    .rowid = AssumeValue(source_rowid_register_),
                                                },
                                                false);
        !mutated.has_value()) {
      return mutated;
    }
  }
  return Append(DeleteTableInstruction{
      .cursor = AssumeValue(mut_->write_cursor),
      .rowid = AssumeValue(source_rowid_register_),
  });
}

std::optional<RegisterId> PlanLowerer::SourceColumnRegister(ColumnId column) const noexcept {
  for (std::size_t index = 0; index < source_columns_.size(); ++index) {
    if (source_columns_[index].catalog_column == column) {
      return source_snapshot_registers_[index];
    }
  }
  return std::nullopt;
}

LoweringResult<void> PlanLowerer::PrepareUpdateRecord(std::optional<Label> skip_row,
                                                      bool rowid_alias_snapshotted) {
  if (!mut_->update_values_first.has_value() || !mut_->update_new_rowid_register.has_value() ||
      !mut_->update_record_register.has_value() || !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("UPDATE replacement resources are incomplete"));
  }
  const BoundMutationTarget& target = bound_update_->target();
  const ConflictAction conflict = bound_update_->conflict_action();
  const auto assignments = bound_update_->assignments();
  const auto rowid = EffectiveMutationExpression(
      assignments, BoundMutationField{.column = target.rowid_alias, .rowid = true});
  if (rowid.has_value()) {
    if (auto emitted = EmitExpression(*rowid, AssumeValue(mut_->update_new_rowid_register));
        !emitted.has_value()) {
      return emitted;
    }
    if (auto integer = Append(MustBeIntegerInstruction{
            .input = AssumeValue(mut_->update_new_rowid_register),
            .output = AssumeValue(mut_->update_new_rowid_register),
        });
        !integer.has_value()) {
      return integer;
    }
  } else if (AssumeValue(mut_->update_new_rowid_register) != AssumeValue(source_rowid_register_)) {
    if (auto copied = Append(CopyInstruction{
            .input = AssumeValue(source_rowid_register_),
            .output = AssumeValue(mut_->update_new_rowid_register),
        });
        !copied.has_value()) {
      return copied;
    }
    if (auto integer = Append(MustBeIntegerInstruction{
            .input = AssumeValue(mut_->update_new_rowid_register),
            .output = AssumeValue(mut_->update_new_rowid_register),
        });
        !integer.has_value()) {
      return integer;
    }
  }
  for (std::size_t index = 0; index < target.columns.size(); ++index) {
    const BoundMutationColumn& column = target.columns[index];
    const RegisterId destination{AssumeValue(mut_->update_values_first).value() +
                                 static_cast<std::uint32_t>(index)};
    if (column.generated_kind != GeneratedColumnKind::None) {
      auto null_const = EnsureNullConstant();
      if (!null_const.has_value()) {
        return std::unexpected(null_const.error());
      }
      if (auto loaded =
              Append(LoadConstantInstruction{.constant = *null_const, .output = destination});
          !loaded.has_value()) {
        return loaded;
      }
      continue;
    }
    if (column.rowid_alias) {
      const std::optional<RegisterId> source = SourceColumnRegister(column.column);
      if (!rowid_alias_snapshotted || !source.has_value() || AssumeValue(source) != destination) {
        auto null_const = EnsureNullConstant();
        if (!null_const.has_value()) {
          return std::unexpected(null_const.error());
        }
        if (auto loaded =
                Append(LoadConstantInstruction{.constant = *null_const, .output = destination});
            !loaded.has_value()) {
          return loaded;
        }
      }
      continue;
    }
    const auto assignment =
        EffectiveMutationExpression(assignments, BoundMutationField{.column = column.column});
    if (assignment.has_value()) {
      if (auto emitted = EmitExpression(*assignment, destination); !emitted.has_value()) {
        return emitted;
      }
    } else {
      const std::optional<RegisterId> source = SourceColumnRegister(column.column);
      if (!source.has_value()) {
        return std::unexpected(InternalFailure("UPDATE target has no source snapshot column"));
      }
      if (AssumeValue(source) != destination) {
        if (auto copied =
                Append(CopyInstruction{.input = AssumeValue(source), .output = destination});
            !copied.has_value()) {
          return copied;
        }
      }
    }
  }
  if (skip_row.has_value()) {
    if (auto nn = EmitNotNullChecks(target, conflict, AssumeValue(mut_->update_values_first), true,
                                    skip_row, false);
        !nn.has_value()) {
      return nn;
    }
  }
  const bool has_generated = !target.generated_columns.empty();
  const bool preapply_affinity = target.strict || has_generated ||
                                 !mut_->index_write_cursors.empty() ||
                                 !target.check_constraints.empty();
  const TableRecordAffinityMode affinity_mode = preapply_affinity
                                                    ? TableRecordAffinityMode::AffinityPreapplied
                                                    : TableRecordAffinityMode::ApplyColumnAffinity;
  if (preapply_affinity) {
    if (auto applied = EmitMutationValueAffinity(target, AssumeValue(mut_->update_values_first),
                                                 has_generated);
        !applied.has_value()) {
      return applied;
    }
  }
  if (auto strict =
          EmitStrictTypeChecks(target, AssumeValue(mut_->update_values_first), has_generated);
      !strict.has_value()) {
    return strict;
  }
  if (has_generated) {
    if (auto gen = EmitGeneratedColumns(target, AssumeValue(mut_->update_values_first),
                                        AssumeValue(mut_->update_new_rowid_register), false);
        !gen.has_value()) {
      return gen;
    }
    if (skip_row.has_value()) {
      if (auto gen_nn = EmitNotNullChecks(target, conflict, AssumeValue(mut_->update_values_first),
                                          true, skip_row, true);
          !gen_nn.has_value()) {
        return gen_nn;
      }
    }
  }
  if (skip_row.has_value()) {
    if (auto checks =
            EmitCheckConstraints(target, conflict, AssumeValue(mut_->update_values_first),
                                 AssumeValue(mut_->update_new_rowid_register), true, skip_row);
        !checks.has_value()) {
      return checks;
    }
  }
  return Append(BuildTableRecordInstruction{
      .cursor = AssumeValue(mut_->write_cursor),
      .first_value = AssumeValue(mut_->update_values_first),
      .value_count = static_cast<std::uint32_t>(target.columns.size()),
      .output = AssumeValue(mut_->update_record_register),
      .affinity_mode = affinity_mode,
  });
}

LoweringResult<void> PlanLowerer::EmitUpdatePoint(Label skip_row, bool rowid_alias_snapshotted) {
  if (!mut_->write_cursor.has_value() || !source_rowid_register_.has_value() ||
      !mut_->update_new_rowid_register.has_value() || !mut_->update_record_register.has_value()) {
    return std::unexpected(InternalFailure("UPDATE point mutation resources are incomplete"));
  }
  if (auto prepared = PrepareUpdateRecord(skip_row, rowid_alias_snapshotted);
      !prepared.has_value()) {
    return prepared;
  }
  const BoundMutationTarget& target = bound_update_->target();
  std::optional<Label> skip_slot = skip_row;
  if (auto unique = EmitUniquenessChecks(target, bound_update_->conflict_action(),
                                         AssumeValue(mut_->update_values_first),
                                         AssumeValue(mut_->update_new_rowid_register),
                                         AssumeValue(source_rowid_register_), true, skip_slot);
      !unique.has_value()) {
    return unique;
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (!index_cursor.updated_by_statement) {
      continue;
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated = EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                                MutationIndexValueRegisters{
                                                    .first_values = std::nullopt,
                                                    .rowid = AssumeValue(source_rowid_register_),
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
    if (auto mutated =
            EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                     MutationIndexValueRegisters{
                                         .first_values = AssumeValue(mut_->update_values_first),
                                         .rowid = AssumeValue(mut_->update_new_rowid_register),
                                     },
                                     true);
        !mutated.has_value()) {
      return mutated;
    }
  }
  return Append(UpdateTableInstruction{
      .cursor = AssumeValue(mut_->write_cursor),
      .old_rowid = AssumeValue(source_rowid_register_),
      .new_rowid = AssumeValue(mut_->update_new_rowid_register),
      .record = AssumeValue(mut_->update_record_register),
  });
}

LoweringResult<void> PlanLowerer::EmitPointMutation(PointMutationKind kind, Label skip_row,
                                                    bool rowid_alias_snapshotted) {
  switch (kind) {
    case PointMutationKind::Delete:
      return EmitDeletePoint();
    case PointMutationKind::Update:
      return EmitUpdatePoint(skip_row, rowid_alias_snapshotted);
  }
  return std::unexpected(InternalFailure("point mutation kind is invalid"));
}

LoweringResult<void> PlanLowerer::OpenMutationWriteCursors() {
  if (!mut_->write_cursor.has_value()) {
    return std::unexpected(InternalFailure("mutation table write cursor is missing"));
  }
  if (auto opened = Append(OpenWriteCursorInstruction{.cursor = AssumeValue(mut_->write_cursor)});
      !opened.has_value()) {
    return opened;
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (auto opened = Append(OpenWriteCursorInstruction{.cursor = index_cursor.cursor});
        !opened.has_value()) {
      return opened;
    }
  }
  if (mut_->conflict_read_cursor.has_value()) {
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = *mut_->conflict_read_cursor});
        !opened.has_value()) {
      return opened;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::CloseMutationWriteCursors() {
  if (mut_->conflict_read_cursor.has_value()) {
    if (auto closed = Append(CloseCursorInstruction{.cursor = *mut_->conflict_read_cursor});
        !closed.has_value()) {
      return closed;
    }
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (auto closed = Append(CloseWriteCursorInstruction{.cursor = index_cursor.cursor});
        !closed.has_value()) {
      return closed;
    }
  }
  if (!mut_->write_cursor.has_value()) {
    return std::unexpected(InternalFailure("mutation table write cursor is missing"));
  }
  return Append(CloseWriteCursorInstruction{.cursor = AssumeValue(mut_->write_cursor)});
}

LoweringResult<void> PlanLowerer::EmitMutationExact(const PhysicalMutationAccess& access,
                                                    PointMutationKind kind) {
  if (!access.key.has_value() || !read_registers_->cursor.has_value() ||
      !mut_->write_cursor.has_value()) {
    return std::unexpected(InternalFailure("exact mutation access metadata is incomplete"));
  }

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(completion.error());
    }
    guard_completion = *completion;
    if (auto guards = EmitMutationPredicates(access.guards, *guard_completion);
        !guards.has_value()) {
      return guards;
    }
  }

  if (auto opened = OpenMutationWriteCursors(); !opened.has_value()) {
    return opened;
  }
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }
  auto key = EmitExpressionAtHome(*access.key);
  if (!key.has_value()) {
    return std::unexpected(key.error());
  }

  auto missing = CreateLabel();
  auto rejected = CreateLabel();
  if (!missing.has_value()) {
    return std::unexpected(missing.error());
  }
  if (!rejected.has_value()) {
    return std::unexpected(rejected.error());
  }
  auto sought = ConvertProgramResult(
      AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor), *key, *missing,
                                          RowIdSeekMode::Equal),
      "unable to emit exact mutation rowid seek");
  if (!sought.has_value()) {
    return std::unexpected(sought.error());
  }
  std::vector<std::uint8_t> exact_required;
  const bool prune_exact = kind == PointMutationKind::Delete
                               ? TryComputeRequiredDeleteColumns(access.residuals, exact_required)
                               : TryComputeRequiredUpdateColumns(access.residuals, exact_required);
  bool rowid_alias_snapshotted = true;
  if (prune_exact && kind == PointMutationKind::Update && bound_update_ != nullptr &&
      bound_update_->target().rowid_alias.has_value() &&
      bound_update_->target().rowid_alias->value < bound_update_->target().columns.size()) {
    const ColumnId alias_col =
        bound_update_->target().columns[bound_update_->target().rowid_alias->value].column;
    for (std::size_t ci = 0U; ci < source_columns_.size() && ci < exact_required.size(); ++ci) {
      if (source_columns_[ci].catalog_column == alias_col) {
        rowid_alias_snapshotted = exact_required[ci] != 0U;
        break;
      }
    }
  }
  if (auto snapshot = SnapshotMutationRow(true, prune_exact ? &exact_required : nullptr);
      !snapshot.has_value()) {
    return snapshot;
  }
  if (auto residuals = EmitMutationPredicates(access.residuals, *rejected);
      !residuals.has_value()) {
    return residuals;
  }
  if (auto mutated = EmitPointMutation(kind, *rejected, rowid_alias_snapshotted);
      !mutated.has_value()) {
    return mutated;
  }
  if (auto bound = BindLabel(*rejected); !bound.has_value()) {
    return bound;
  }
  if (auto closed = CloseMutationWriteCursors(); !closed.has_value()) {
    return closed;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }

  if (auto bound = BindLabel(*missing); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !closed.has_value()) {
    return closed;
  }
  if (auto closed = CloseMutationWriteCursors(); !closed.has_value()) {
    return closed;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }

  if (guard_completion.has_value()) {
    if (auto bound = BindLabel(*guard_completion); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDeleteScan(const PhysicalMutationAccess& access) {
  if (!read_registers_->cursor.has_value() || !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("one-pass DELETE scan resources are incomplete"));
  }
  const CursorId cursor = AssumeValue(read_registers_->cursor);
  const BoundMutationTarget& target = bound_delete_->target();
  if (mut_->index_write_cursors.size() != target.indexes.size()) {
    return std::unexpected(InternalFailure("one-pass DELETE index cursor metadata is incomplete"));
  }

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(completion.error());
    }
    guard_completion = *completion;
    if (auto guards = EmitMutationPredicates(access.guards, *guard_completion);
        !guards.has_value()) {
      return guards;
    }
  }

  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (auto opened = Append(OpenWriteCursorInstruction{.cursor = index_cursor.cursor});
        !opened.has_value()) {
      return opened;
    }
  }
  if (auto opened = Append(OpenMutationCursorInstruction{.cursor = cursor}); !opened.has_value()) {
    return opened;
  }
  auto exhausted = CreateLabel();
  auto candidate = CreateLabel();
  std::optional<Label> advance;
  if (!access.residuals.empty()) {
    auto created = CreateLabel();
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    advance = *created;
  }
  if (!exhausted.has_value()) {
    return std::unexpected(exhausted.error());
  }
  if (!candidate.has_value()) {
    return std::unexpected(candidate.error());
  }
  if (access.kind == MutationAccessKind::RowIdRange && access.lower_bound.has_value()) {
    auto lower_key = EmitExpressionAtHome(access.lower_bound->key);
    if (!lower_key.has_value()) {
      return std::unexpected(lower_key.error());
    }
    const RowIdSeekMode seek_mode =
        access.lower_bound->inclusive ? RowIdSeekMode::GreaterOrEqual : RowIdSeekMode::Greater;
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekRowId(cursor, *lower_key, *exhausted, seek_mode),
        "unable to emit one-pass DELETE range seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  } else {
    auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(cursor, *exhausted),
                                        "unable to emit one-pass DELETE rewind");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }
  std::optional<RegisterId> upper_key;
  std::optional<Label> positioned_end;
  if (access.kind == MutationAccessKind::RowIdRange && access.upper_bound.has_value()) {
    auto emitted_upper = EmitExpressionAtHome(access.upper_bound->key);
    if (!emitted_upper.has_value()) {
      return std::unexpected(emitted_upper.error());
    }
    upper_key = *emitted_upper;
    auto end_label = CreateLabel();
    if (!end_label.has_value()) {
      return std::unexpected(end_label.error());
    }
    positioned_end = *end_label;
  }
  if (auto bound = BindLabel(*candidate); !bound.has_value()) {
    return bound;
  }
  if (upper_key.has_value() && access.upper_bound.has_value() && positioned_end.has_value()) {
    if (!read_registers_->rowid_range_end.has_value()) {
      return std::unexpected(InternalFailure("DELETE rowid range end resources are incomplete"));
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    const lowering_internal::RowIdTraversal traversal{
        .end = &*access.upper_bound,
        .end_comparison =
            access.upper_bound->inclusive ? SqlComparison::Greater : SqlComparison::GreaterEqual,
    };
    const lowering_internal::RowIdRangeEndRegisters& range_end = *read_registers_->rowid_range_end;
    if (auto checked = EmitRowIdTraversalEndCheck(AssumeValue(builder_), traversal, cursor,
                                                  *upper_key, range_end.rowid, range_end.comparison,
                                                  *binary, *positioned_end);
        !checked.has_value()) {
      return checked;
    }
  }
  std::vector<std::uint8_t> delete_scan_required;
  const bool prune_delete_scan =
      TryComputeRequiredDeleteColumns(access.residuals, delete_scan_required);
  if (auto snapshot =
          SnapshotMutationRow(false, prune_delete_scan ? &delete_scan_required : nullptr);
      !snapshot.has_value()) {
    return snapshot;
  }
  if (advance.has_value()) {
    if (auto residuals = EmitMutationPredicates(access.residuals, *advance);
        !residuals.has_value()) {
      return residuals;
    }
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (index_cursor.target_index >= target.indexes.size()) {
      return std::unexpected(InternalFailure("DELETE index cursor metadata is incomplete"));
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated = EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                                MutationIndexValueRegisters{
                                                    .first_values = std::nullopt,
                                                    .rowid = AssumeValue(source_rowid_register_),
                                                },
                                                false);
        !mutated.has_value()) {
      return mutated;
    }
  }
  auto deleted =
      ConvertProgramResult(AssumeValue(builder_).EmitDeleteCurrentTable(cursor, *exhausted),
                           "unable to emit one-pass DELETE mutation");
  if (!deleted.has_value()) {
    return std::unexpected(deleted.error());
  }
  if (auto jumped = EmitJump(*candidate); !jumped.has_value()) {
    return jumped;
  }
  if (advance.has_value()) {
    if (auto bound = BindLabel(*advance); !bound.has_value()) {
      return bound;
    }
    auto next = ConvertProgramResult(AssumeValue(builder_).EmitNext(cursor, *candidate),
                                     "unable to emit one-pass DELETE advance");
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
  }
  if (auto bound = BindLabel(*exhausted); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = cursor}); !closed.has_value()) {
    return closed;
  }
  if (positioned_end.has_value()) {
    auto after_close = CreateLabel();
    if (!after_close.has_value()) {
      return std::unexpected(after_close.error());
    }
    if (auto jumped = EmitJump(*after_close); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
      return bound;
    }
    if (auto closed = Append(CloseCursorInstruction{.cursor = cursor}); !closed.has_value()) {
      return closed;
    }
    if (auto bound = BindLabel(*after_close); !bound.has_value()) {
      return bound;
    }
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (auto closed = Append(CloseWriteCursorInstruction{.cursor = index_cursor.cursor});
        !closed.has_value()) {
      return closed;
    }
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }
  if (guard_completion.has_value()) {
    if (auto bound = BindLabel(*guard_completion); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitUpdateScan(const PhysicalMutationAccess& access) {
  if (!read_registers_->cursor.has_value() || !mut_->write_cursor.has_value() ||
      !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("one-pass UPDATE scan resources are incomplete"));
  }
  const CursorId cursor = AssumeValue(read_registers_->cursor);

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(completion.error());
    }
    guard_completion = *completion;
    if (auto guards = EmitMutationPredicates(access.guards, *guard_completion);
        !guards.has_value()) {
      return guards;
    }
  }

  if (auto opened = OpenMutationWriteCursors(); !opened.has_value()) {
    return opened;
  }
  if (auto opened = Append(OpenMutationCursorInstruction{.cursor = cursor}); !opened.has_value()) {
    return opened;
  }
  auto exhausted = CreateLabel();
  auto candidate = CreateLabel();
  auto advance = CreateLabel();
  if (!exhausted.has_value()) {
    return std::unexpected(exhausted.error());
  }
  if (!candidate.has_value()) {
    return std::unexpected(candidate.error());
  }
  if (!advance.has_value()) {
    return std::unexpected(advance.error());
  }
  if (access.kind == MutationAccessKind::RowIdRange && access.lower_bound.has_value()) {
    auto lower_key = EmitExpressionAtHome(access.lower_bound->key);
    if (!lower_key.has_value()) {
      return std::unexpected(lower_key.error());
    }
    const RowIdSeekMode seek_mode =
        access.lower_bound->inclusive ? RowIdSeekMode::GreaterOrEqual : RowIdSeekMode::Greater;
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekRowId(cursor, *lower_key, *exhausted, seek_mode),
        "unable to emit one-pass UPDATE range seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  } else {
    auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(cursor, *exhausted),
                                        "unable to emit one-pass UPDATE rewind");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }
  std::optional<RegisterId> upper_key;
  std::optional<Label> positioned_end;
  if (access.kind == MutationAccessKind::RowIdRange && access.upper_bound.has_value()) {
    auto emitted_upper = EmitExpressionAtHome(access.upper_bound->key);
    if (!emitted_upper.has_value()) {
      return std::unexpected(emitted_upper.error());
    }
    upper_key = *emitted_upper;
    auto end_label = CreateLabel();
    if (!end_label.has_value()) {
      return std::unexpected(end_label.error());
    }
    positioned_end = *end_label;
  }
  if (auto bound = BindLabel(*candidate); !bound.has_value()) {
    return bound;
  }
  if (upper_key.has_value() && access.upper_bound.has_value() && positioned_end.has_value()) {
    if (!read_registers_->rowid_range_end.has_value()) {
      return std::unexpected(InternalFailure("UPDATE rowid range end resources are incomplete"));
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    const lowering_internal::RowIdTraversal traversal{
        .end = &*access.upper_bound,
        .end_comparison =
            access.upper_bound->inclusive ? SqlComparison::Greater : SqlComparison::GreaterEqual,
    };
    const lowering_internal::RowIdRangeEndRegisters& range_end = *read_registers_->rowid_range_end;
    if (auto checked = EmitRowIdTraversalEndCheck(AssumeValue(builder_), traversal, cursor,
                                                  *upper_key, range_end.rowid, range_end.comparison,
                                                  *binary, *positioned_end);
        !checked.has_value()) {
      return checked;
    }
  }
  std::vector<std::uint8_t> update_scan_required;
  const bool prune_update_scan =
      TryComputeRequiredUpdateColumns(access.residuals, update_scan_required);
  bool rowid_alias_snapshotted = true;
  if (prune_update_scan && bound_update_ != nullptr &&
      bound_update_->target().rowid_alias.has_value() &&
      bound_update_->target().rowid_alias->value < bound_update_->target().columns.size()) {
    const ColumnId alias_col =
        bound_update_->target().columns[bound_update_->target().rowid_alias->value].column;
    for (std::size_t ci = 0U; ci < source_columns_.size() && ci < update_scan_required.size();
         ++ci) {
      if (source_columns_[ci].catalog_column == alias_col) {
        rowid_alias_snapshotted = update_scan_required[ci] != 0U;
        break;
      }
    }
  }
  if (auto snapshot =
          SnapshotMutationRow(false, prune_update_scan ? &update_scan_required : nullptr);
      !snapshot.has_value()) {
    return snapshot;
  }
  if (auto residuals = EmitMutationPredicates(access.residuals, *advance); !residuals.has_value()) {
    return residuals;
  }
  if (auto prepared = PrepareUpdateRecord(*advance, rowid_alias_snapshotted);
      !prepared.has_value()) {
    return prepared;
  }
  const BoundMutationTarget& target = bound_update_->target();
  std::optional<Label> skip_slot = *advance;
  if (auto unique = EmitUniquenessChecks(target, bound_update_->conflict_action(),
                                         AssumeValue(mut_->update_values_first),
                                         AssumeValue(mut_->update_new_rowid_register),
                                         AssumeValue(source_rowid_register_), true, skip_slot);
      !unique.has_value()) {
    return unique;
  }
  for (const MutationIndexCursor& index_cursor : mut_->index_write_cursors) {
    if (!index_cursor.updated_by_statement) {
      continue;
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated = EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                                MutationIndexValueRegisters{
                                                    .first_values = std::nullopt,
                                                    .rowid = AssumeValue(source_rowid_register_),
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
    if (auto mutated =
            EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                     MutationIndexValueRegisters{
                                         .first_values = AssumeValue(mut_->update_values_first),
                                         .rowid = AssumeValue(mut_->update_new_rowid_register),
                                     },
                                     true);
        !mutated.has_value()) {
      return mutated;
    }
  }
  if (auto updated = Append(UpdateCurrentTableInstruction{
          .cursor = cursor,
          .record = AssumeValue(mut_->update_record_register),
      });
      !updated.has_value()) {
    return updated;
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  auto next = ConvertProgramResult(AssumeValue(builder_).EmitNext(cursor, *candidate),
                                   "unable to emit one-pass UPDATE advance");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  if (auto bound = BindLabel(*exhausted); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = cursor}); !closed.has_value()) {
    return closed;
  }
  if (positioned_end.has_value()) {
    auto after_close = CreateLabel();
    if (!after_close.has_value()) {
      return std::unexpected(after_close.error());
    }
    if (auto jumped = EmitJump(*after_close); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
      return bound;
    }
    if (auto closed = Append(CloseCursorInstruction{.cursor = cursor}); !closed.has_value()) {
      return closed;
    }
    if (auto bound = BindLabel(*after_close); !bound.has_value()) {
      return bound;
    }
  }
  if (auto closed = CloseMutationWriteCursors(); !closed.has_value()) {
    return closed;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }
  if (guard_completion.has_value()) {
    if (auto bound = BindLabel(*guard_completion); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitDelete(const PhysicalDeleteMutation& delete_plan) {
  switch (delete_plan.access.kind) {
    case MutationAccessKind::Empty:
      return Append(HaltInstruction{});
    case MutationAccessKind::RowIdLookup:
      return EmitMutationExact(delete_plan.access, PointMutationKind::Delete);
    case MutationAccessKind::TableScan:
    case MutationAccessKind::RowIdRange:
      if (delete_plan.collect_original_rowids) {
        return EmitCollectedMutationScan(delete_plan.access, PointMutationKind::Delete);
      }
      return EmitDeleteScan(delete_plan.access);
  }
  return std::unexpected(InternalFailure("physical DELETE access kind is invalid"));
}

LoweringResult<void> PlanLowerer::EmitCollectedMutationScan(const PhysicalMutationAccess& access,
                                                            PointMutationKind kind) {
  if (!read_registers_->cursor.has_value() || !mut_->write_cursor.has_value() ||
      !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("collected mutation scan resources are incomplete"));
  }

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(completion.error());
    }
    guard_completion = *completion;
    if (auto guards = EmitMutationPredicates(access.guards, *guard_completion);
        !guards.has_value()) {
      return guards;
    }
  }

  if (auto cleared = Append(ClearRowIdListInstruction{}); !cleared.has_value()) {
    return cleared;
  }
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }
  auto collection_exhausted = CreateLabel();
  auto collection_candidate = CreateLabel();
  auto collection_advance = CreateLabel();
  if (!collection_exhausted.has_value()) {
    return std::unexpected(collection_exhausted.error());
  }
  if (!collection_candidate.has_value()) {
    return std::unexpected(collection_candidate.error());
  }
  if (!collection_advance.has_value()) {
    return std::unexpected(collection_advance.error());
  }
  const CursorId read_cursor = AssumeValue(read_registers_->cursor);
  if (access.kind == MutationAccessKind::RowIdRange && access.lower_bound.has_value()) {
    auto lower_key = EmitExpressionAtHome(access.lower_bound->key);
    if (!lower_key.has_value()) {
      return std::unexpected(lower_key.error());
    }
    const RowIdSeekMode seek_mode =
        access.lower_bound->inclusive ? RowIdSeekMode::GreaterOrEqual : RowIdSeekMode::Greater;
    auto sought =
        ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(read_cursor, *lower_key,
                                                                 *collection_exhausted, seek_mode),
                             "unable to emit mutation collection range seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
  } else {
    auto rewound =
        ConvertProgramResult(AssumeValue(builder_).EmitRewind(read_cursor, *collection_exhausted),
                             "unable to emit UPDATE collection rewind");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
  }
  std::optional<RegisterId> upper_key;
  std::optional<Label> positioned_end;
  if (access.kind == MutationAccessKind::RowIdRange && access.upper_bound.has_value()) {
    auto emitted_upper = EmitExpressionAtHome(access.upper_bound->key);
    if (!emitted_upper.has_value()) {
      return std::unexpected(emitted_upper.error());
    }
    upper_key = *emitted_upper;
    auto end_label = CreateLabel();
    if (!end_label.has_value()) {
      return std::unexpected(end_label.error());
    }
    positioned_end = *end_label;
  }
  if (auto bound = BindLabel(*collection_candidate); !bound.has_value()) {
    return bound;
  }
  if (upper_key.has_value() && access.upper_bound.has_value() && positioned_end.has_value()) {
    if (!read_registers_->rowid_range_end.has_value()) {
      return std::unexpected(
          InternalFailure("collected mutation rowid range end resources are incomplete"));
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    const lowering_internal::RowIdTraversal traversal{
        .end = &*access.upper_bound,
        .end_comparison =
            access.upper_bound->inclusive ? SqlComparison::Greater : SqlComparison::GreaterEqual,
    };
    const lowering_internal::RowIdRangeEndRegisters& range_end = *read_registers_->rowid_range_end;
    if (auto checked = EmitRowIdTraversalEndCheck(AssumeValue(builder_), traversal, read_cursor,
                                                  *upper_key, range_end.rowid, range_end.comparison,
                                                  *binary, *positioned_end);
        !checked.has_value()) {
      return checked;
    }
  }
  std::vector<std::uint8_t> pass1_required;
  const bool prune_pass1 = TryCollectMutationExpressionColumns(access.residuals, pass1_required);
  if (auto snapshot = SnapshotMutationRow(false, prune_pass1 ? &pass1_required : nullptr);
      !snapshot.has_value()) {
    return snapshot;
  }
  if (auto residuals = EmitMutationPredicates(access.residuals, *collection_advance);
      !residuals.has_value()) {
    return residuals;
  }
  if (auto appended = Append(AppendRowIdListInstruction{
          .input = AssumeValue(source_rowid_register_),
      });
      !appended.has_value()) {
    return appended;
  }
  if (auto bound = BindLabel(*collection_advance); !bound.has_value()) {
    return bound;
  }
  auto next_row = ConvertProgramResult(
      AssumeValue(builder_).EmitNext(AssumeValue(read_registers_->cursor), *collection_candidate),
      "unable to emit UPDATE collection advance");
  if (!next_row.has_value()) {
    return std::unexpected(next_row.error());
  }

  if (auto bound = BindLabel(*collection_exhausted); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = read_cursor}); !closed.has_value()) {
    return closed;
  }
  if (positioned_end.has_value()) {
    auto after_close = CreateLabel();
    if (!after_close.has_value()) {
      return std::unexpected(after_close.error());
    }
    if (auto jumped = EmitJump(*after_close); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
      return bound;
    }
    if (auto closed = Append(CloseCursorInstruction{.cursor = read_cursor}); !closed.has_value()) {
      return closed;
    }
    if (auto bound = BindLabel(*after_close); !bound.has_value()) {
      return bound;
    }
  }

  auto no_matches = CreateLabel();
  auto mutation_loop = CreateLabel();
  auto missing_row = CreateLabel();
  auto list_advance = CreateLabel();
  if (!no_matches.has_value()) {
    return std::unexpected(no_matches.error());
  }
  if (!mutation_loop.has_value()) {
    return std::unexpected(mutation_loop.error());
  }
  if (!missing_row.has_value()) {
    return std::unexpected(missing_row.error());
  }
  if (!list_advance.has_value()) {
    return std::unexpected(list_advance.error());
  }
  auto list_rewound = ConvertProgramResult(
      AssumeValue(builder_).EmitRewindRowIdList(AssumeValue(source_rowid_register_), *no_matches),
      "unable to rewind collected mutation rowids");
  if (!list_rewound.has_value()) {
    return std::unexpected(list_rewound.error());
  }
  if (auto opened = OpenMutationWriteCursors(); !opened.has_value()) {
    return opened;
  }
  if (auto bound = BindLabel(*mutation_loop); !bound.has_value()) {
    return bound;
  }
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }
  auto row_sought =
      ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor),
                                                               AssumeValue(source_rowid_register_),
                                                               *missing_row, RowIdSeekMode::Equal),
                           "unable to seek a collected mutation rowid");
  if (!row_sought.has_value()) {
    return std::unexpected(row_sought.error());
  }
  std::vector<std::uint8_t> pass2_required;
  const bool prune_pass2 = kind == PointMutationKind::Delete
                               ? TryComputeRequiredDeleteColumns({}, pass2_required)
                               : TryComputeRequiredUpdateColumns({}, pass2_required);
  bool rowid_alias_snapshotted = true;
  if (prune_pass2 && kind == PointMutationKind::Update && bound_update_ != nullptr &&
      bound_update_->target().rowid_alias.has_value() &&
      bound_update_->target().rowid_alias->value < bound_update_->target().columns.size()) {
    const ColumnId alias_col =
        bound_update_->target().columns[bound_update_->target().rowid_alias->value].column;
    for (std::size_t ci = 0U; ci < source_columns_.size() && ci < pass2_required.size(); ++ci) {
      if (source_columns_[ci].catalog_column == alias_col) {
        rowid_alias_snapshotted = pass2_required[ci] != 0U;
        break;
      }
    }
  }
  if (auto snapshot = SnapshotMutationRow(true, prune_pass2 ? &pass2_required : nullptr);
      !snapshot.has_value()) {
    return snapshot;
  }
  if (auto mutated = EmitPointMutation(kind, *list_advance, rowid_alias_snapshotted);
      !mutated.has_value()) {
    return mutated;
  }
  if (auto jumped = EmitJump(*list_advance); !jumped.has_value()) {
    return jumped;
  }

  if (auto bound = BindLabel(*missing_row); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !closed.has_value()) {
    return closed;
  }
  if (auto bound = BindLabel(*list_advance); !bound.has_value()) {
    return bound;
  }
  auto next = ConvertProgramResult(
      AssumeValue(builder_).EmitNextRowIdList(AssumeValue(source_rowid_register_), *mutation_loop),
      "unable to advance collected mutation rowids");
  if (!next.has_value()) {
    return std::unexpected(next.error());
  }
  if (auto closed = CloseMutationWriteCursors(); !closed.has_value()) {
    return closed;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }

  if (auto bound = BindLabel(*no_matches); !bound.has_value()) {
    return bound;
  }
  if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
    return halted;
  }
  if (guard_completion.has_value()) {
    if (auto bound = BindLabel(*guard_completion); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitUpdate(const PhysicalUpdateMutation& update) {
  switch (update.access.kind) {
    case MutationAccessKind::Empty:
      return Append(HaltInstruction{});
    case MutationAccessKind::RowIdLookup:
      return EmitMutationExact(update.access, PointMutationKind::Update);
    case MutationAccessKind::TableScan:
    case MutationAccessKind::RowIdRange:
      if (update.collect_original_rowids) {
        return EmitCollectedMutationScan(update.access, PointMutationKind::Update);
      }
      return EmitUpdateScan(update.access);
  }
  return std::unexpected(InternalFailure("physical UPDATE access kind is invalid"));
}

LoweringResult<void> PlanLowerer::EmitMutationValueAffinity(const BoundMutationTarget& target,
                                                            RegisterId first_value,
                                                            bool skip_generated) {
  for (std::size_t index = 0; index < target.columns.size(); ++index) {
    const BoundMutationColumn& column = target.columns[index];
    if (column.rowid_alias ||
        (skip_generated && column.generated_kind != GeneratedColumnKind::None)) {
      continue;
    }
    const RegisterId value{
        first_value.value() + static_cast<std::uint32_t>(index),
    };
    if (column.affinity == TypeAffinity::Real) {
      if (auto applied = Append(RealStorageAffinityInstruction{.input = value, .output = value});
          !applied.has_value()) {
        return applied;
      }
    } else if (auto applied = Append(ApplyAffinityInstruction{
                   .input = value,
                   .affinity = column.affinity,
                   .output = value,
               });
               !applied.has_value()) {
      return applied;
    }
  }
  return {};
}

LoweringResult<std::uint32_t> PlanLowerer::EmitMutationIndexKey(
    const BoundMutationTarget& target, const BoundIndexMaintenance& index,
    MutationIndexValueRegisters registers) {
  if (!mut_->mutation_index_key_first.has_value() || index.terms.empty() ||
      index.terms.size() > mut_->mutation_index_key_capacity) {
    return std::unexpected(InternalFailure("mutation index key register block is invalid"));
  }
  for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
    const BoundIndexTerm& term = index.terms[term_index];
    const RegisterId destination{AssumeValue(mut_->mutation_index_key_first).value() +
                                 static_cast<std::uint32_t>(term_index)};
    if (term.expression.has_value()) {
      const auto saved_binding =
          std::exchange(mut_->check_register_binding,
                        registers.first_values.has_value()
                            ? std::optional<CheckRegisterBinding>{CheckRegisterBinding{
                                  .values_first = *registers.first_values,
                                  .rowid_register = registers.rowid,
                                  .source_column_begin = target.check_source_column_begin,
                                  .column_count = target.columns.size(),
                                  .rowid_alias = target.rowid_alias,
                              }}
                            : mut_->check_register_binding);
      auto emitted = EmitExpression(*term.expression, destination);
      mut_->check_register_binding = saved_binding;
      if (!emitted.has_value()) {
        return std::unexpected(emitted.error());
      }
      continue;
    }
    RegisterId source = registers.rowid;
    if (term.column.has_value()) {
      const std::optional<std::uint32_t> column_index = TargetColumnIndex(target, *term.column);
      if (!column_index.has_value()) {
        return std::unexpected(InternalFailure("index maintenance term targets an unknown column"));
      }
      if (!target.columns[*column_index].rowid_alias) {
        if (registers.first_values.has_value()) {
          source = RegisterId{registers.first_values->value() +
                              static_cast<std::uint32_t>(*column_index)};
        } else {
          const std::optional<RegisterId> source_register = SourceColumnRegister(*term.column);
          if (!source_register.has_value()) {
            return std::unexpected(
                InternalFailure("index maintenance term has no source snapshot column"));
          }
          source = *source_register;
        }
      }
    } else if (!term.rowid) {
      return std::unexpected(InternalFailure("index maintenance term has no physical source"));
    }
    if (auto copied = Append(CopyInstruction{
            .input = source,
            .output = destination,
        });
        !copied.has_value()) {
      return std::unexpected(copied.error());
    }
  }
  return static_cast<std::uint32_t>(index.terms.size());
}

LoweringResult<void> PlanLowerer::EmitInsert() {
  if (!mut_->write_cursor.has_value() || !mut_->insert_values_first.has_value() ||
      !mut_->insert_rowid_register.has_value() || !mut_->insert_record_register.has_value()) {
    return std::unexpected(InternalFailure("INSERT lowering resources are incomplete"));
  }
  const BoundMutationTarget& target = bound_insert_->target();
  if (mut_->insert_default_constants.size() != target.columns.size() ||
      mut_->index_write_cursors.size() != target.indexes.size()) {
    return std::unexpected(InternalFailure("INSERT descriptor metadata is incomplete"));
  }

  const auto open_all_write_cursors = [&]() -> LoweringResult<void> {
    if (auto opened = OpenMutationWriteCursors(); !opened.has_value()) {
      return opened;
    }
    if (mut_->sequence_write_cursor.has_value()) {
      if (auto opened = Append(OpenWriteCursorInstruction{.cursor = *mut_->sequence_write_cursor});
          !opened.has_value()) {
        return opened;
      }
      if (auto loaded = Append(LoadAutoIncrementInstruction{
              .sequence_cursor = *mut_->sequence_write_cursor,
              .table_name = AssumeValue(mut_->autoinc_table_name_constant),
              .first_output = AssumeValue(mut_->autoinc_state_first),
          });
          !loaded.has_value()) {
        return loaded;
      }
    }
    return {};
  };

  const auto close_all_write_cursors = [&]() -> LoweringResult<void> {
    if (mut_->sequence_write_cursor.has_value()) {
      if (auto stored = Append(StoreAutoIncrementInstruction{
              .sequence_cursor = *mut_->sequence_write_cursor,
              .table_name = AssumeValue(mut_->autoinc_table_name_constant),
              .first_state = AssumeValue(mut_->autoinc_state_first),
          });
          !stored.has_value()) {
        return stored;
      }
      if (auto closed = Append(CloseWriteCursorInstruction{.cursor = *mut_->sequence_write_cursor});
          !closed.has_value()) {
        return closed;
      }
    }
    return CloseMutationWriteCursors();
  };

  if (const auto source_query = bound_insert_->source_query(); source_query.has_value()) {
    if (!mut_->insert_source_relation.has_value() || !mut_->insert_source_cursor.has_value()) {
      return std::unexpected(InternalFailure("INSERT SELECT relation descriptors are missing"));
    }
    const RelationId source_relation = *mut_->insert_source_relation;
    const CursorId source_cursor = *mut_->insert_source_cursor;
    const BoundQueryId source_id = *source_query;
    if (source_id.value() == 0U || source_id.value() > statement_.query_frames.size()) {
      return std::unexpected(InternalFailure("INSERT SELECT source query frame is out of range"));
    }
    if (auto opened = Append(OpenRelationInstruction{.relation = source_relation});
        !opened.has_value()) {
      return opened;
    }
    PlanLowerer& source_frame = *statement_.query_frames[source_id.value() - 1U];
    if (auto populated = source_frame.EmitMaterializedQuery(*this, source_relation);
        !populated.has_value()) {
      return populated;
    }
    if (auto sealed = Append(SealRelationInstruction{.relation = source_relation});
        !sealed.has_value()) {
      return sealed;
    }
    if (auto opened = open_all_write_cursors(); !opened.has_value()) {
      return opened;
    }
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = source_cursor});
        !opened.has_value()) {
      return opened;
    }
    auto done = CreateLabel();
    auto row_loop = CreateLabel();
    auto skip_row = CreateLabel();
    if (!done.has_value()) {
      return std::unexpected(done.error());
    }
    if (!row_loop.has_value()) {
      return std::unexpected(row_loop.error());
    }
    if (!skip_row.has_value()) {
      return std::unexpected(skip_row.error());
    }
    auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(source_cursor, *done),
                                        "unable to emit INSERT SELECT source rewind");
    if (!rewound.has_value()) {
      return std::unexpected(rewound.error());
    }
    if (auto bound = BindLabel(*row_loop); !bound.has_value()) {
      return bound;
    }
    if (auto defaults = EmitLoadInsertDefaults(target); !defaults.has_value()) {
      return defaults;
    }
    const auto fields = bound_insert_->target_fields();
    for (std::size_t idx = 0; idx < fields.size(); ++idx) {
      if (!fields[idx].effective) {
        continue;
      }
      RegisterId dest = AssumeValue(mut_->insert_rowid_register);
      if (!fields[idx].target.rowid) {
        const std::optional<std::uint32_t> col_idx =
            TargetColumnIndex(target, AssumeValue(fields[idx].target.column));
        if (!col_idx.has_value()) {
          return std::unexpected(InternalFailure("INSERT SELECT target column is out of range"));
        }
        dest = RegisterId{AssumeValue(mut_->insert_values_first).value() + *col_idx};
      }
      if (auto read = Append(ReadFieldInstruction{
              .cursor = source_cursor,
              .field = CursorFieldId{static_cast<std::uint32_t>(idx)},
              .output = dest,
          });
          !read.has_value()) {
        return read;
      }
    }
    std::optional<Label> skip_slot = *skip_row;
    if (auto row_emitted = EmitInsertRow(skip_slot); !row_emitted.has_value()) {
      return row_emitted;
    }
    if (auto bound = BindLabel(*skip_row); !bound.has_value()) {
      return bound;
    }
    auto next = ConvertProgramResult(AssumeValue(builder_).EmitNext(source_cursor, *row_loop),
                                     "unable to emit INSERT SELECT source advance");
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
    if (auto bound = BindLabel(*done); !bound.has_value()) {
      return bound;
    }
    if (auto closed = Append(CloseCursorInstruction{.cursor = source_cursor});
        !closed.has_value()) {
      return closed;
    }
    if (auto closed = Append(CloseRelationInstruction{.relation = source_relation});
        !closed.has_value()) {
      return closed;
    }
    if (auto closed = close_all_write_cursors(); !closed.has_value()) {
      return closed;
    }
    return Append(HaltInstruction{});
  }

  if (auto inputs = EmitInsertValuesInputs(target); !inputs.has_value()) {
    return inputs;
  }
  if (auto opened = open_all_write_cursors(); !opened.has_value()) {
    return opened;
  }
  std::optional<Label> skip_row;
  if (auto row_emitted = EmitInsertRow(skip_row); !row_emitted.has_value()) {
    return row_emitted;
  }
  if (skip_row.has_value()) {
    if (auto bound = BindLabel(*skip_row); !bound.has_value()) {
      return bound;
    }
  }
  if (auto closed = close_all_write_cursors(); !closed.has_value()) {
    return closed;
  }
  return Append(HaltInstruction{});
}

std::optional<std::uint32_t> PlanLowerer::TargetColumnIndex(const BoundMutationTarget& target,
                                                            ColumnId column) noexcept {
  const std::span<const BoundMutationColumn> columns = target.columns;
  const auto found = std::ranges::find_if(columns, [column](const BoundMutationColumn& candidate) {
    return candidate.column == column;
  });
  if (found == columns.end()) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(std::distance(columns.begin(), found));
}

LoweringResult<bool> PlanLowerer::UpdateAssignmentsAffectIndex(
    const BoundMutationTarget& target, std::span<const BoundUpdateAssignment> assignments,
    const BoundIndexMaintenance& index) {
  const bool rowid_assigned =
      std::ranges::any_of(assignments, [](const BoundUpdateAssignment& assignment) {
        return assignment.effective && assignment.target.rowid;
      });
  for (const BoundIndexTerm& term : index.terms) {
    if (term.rowid) {
      if (rowid_assigned) {
        return true;
      }
      continue;
    }
    if (term.expression.has_value()) {
      if (term.references_rowid && rowid_assigned) {
        return true;
      }
      for (std::size_t col_idx = 0U;
           col_idx < term.references_column.size() && col_idx < target.columns.size(); ++col_idx) {
        if (!term.references_column[col_idx]) {
          continue;
        }
        if (target.columns[col_idx].generated_kind != GeneratedColumnKind::None) {
          return true;
        }
        if (target.columns[col_idx].rowid_alias && rowid_assigned) {
          return true;
        }
        const ColumnId ref_col = target.columns[col_idx].column;
        for (const BoundUpdateAssignment& assignment : assignments) {
          if (assignment.effective && assignment.target.column == ref_col) {
            return true;
          }
        }
      }
      continue;
    }
    if (!term.column.has_value()) {
      return std::unexpected(
          InternalFailure("bound index maintenance term has no physical source"));
    }
    const ColumnId indexed_column = term.column.value();
    const std::optional<std::uint32_t> target_col_idx = TargetColumnIndex(target, indexed_column);
    if (!target_col_idx.has_value()) {
      return std::unexpected(
          InternalFailure("bound index maintenance term targets an unknown column"));
    }
    if (target.columns[*target_col_idx].generated_kind != GeneratedColumnKind::None) {
      return true;
    }
    for (const BoundUpdateAssignment& assignment : assignments) {
      if (!assignment.effective || !assignment.target.column.has_value()) {
        continue;
      }
      const ColumnId assigned_column = assignment.target.column.value();
      if (!TargetColumnIndex(target, assigned_column).has_value()) {
        return std::unexpected(
            InternalFailure("effective UPDATE assignment targets an unknown column"));
      }
      if (assigned_column == indexed_column) {
        return true;
      }
    }
  }
  if (index.partial_predicate.has_value()) {
    if (index.partial_references_rowid && rowid_assigned) {
      return true;
    }
    for (std::size_t col_idx = 0U;
         col_idx < index.partial_references_column.size() && col_idx < target.columns.size();
         ++col_idx) {
      if (!index.partial_references_column[col_idx]) {
        continue;
      }
      if (target.columns[col_idx].generated_kind != GeneratedColumnKind::None) {
        return true;
      }
      if (target.columns[col_idx].rowid_alias && rowid_assigned) {
        return true;
      }
      const ColumnId ref_col = target.columns[col_idx].column;
      for (const BoundUpdateAssignment& assignment : assignments) {
        if (assignment.effective && assignment.target.column == ref_col) {
          return true;
        }
      }
    }
  }
  return false;
}

LoweringResult<bool> PlanLowerer::UpdateAffectsIndex(const BoundUpdate& update,
                                                     const BoundIndexMaintenance& index) {
  return UpdateAssignmentsAffectIndex(update.target(), update.assignments(), index);
}

}  // namespace modern_sqlite::lowering_detail
