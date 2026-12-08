#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LowerPlanResult PlanLowerer::RunMutation() {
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

LowerPlanResult PlanLowerer::RunInsert(const PhysicalInsertMutation& insert) {
  if (bound_insert_ == nullptr ||
      !std::holds_alternative<LogicalInsertMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical INSERT plan has inconsistent ownership"));
  }
  if (bound_insert_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound INSERT does not retain a catalog"));
  }
  if (auto layout = BuildInsertRegisterLayout(); !layout.has_value()) {
    return std::unexpected(std::move(layout.error()));
  }
  if (auto queries = PrepareMutationQueries(); !queries.has_value()) {
    return std::unexpected(std::move(queries.error()));
  }

  const CatalogVersion version = bound_insert_->required_catalog_version();
  if (auto created = CreateStatementBuilder(version); !created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }

  const ProgramRollbackMode rollback_mode = insert.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  const BoundMutationTarget& target = bound_insert_->target();
  const ConflictAction conflict = bound_insert_->conflict_action();
  const bool has_replace = HasAnyReplaceConflict(target, conflict, true);
  const bool multi_write =
      bound_insert_->source_query().has_value() || target.autoincrement || has_replace;
  const bool may_abort =
      multi_write || target.strict || !target.generated_columns.empty() ||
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
    return std::unexpected(std::move(metadata.error()));
  }
  if (auto constants = AddBoundConstants(); !constants.has_value()) {
    return std::unexpected(std::move(constants.error()));
  }
  if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
    return std::unexpected(std::move(symbols.error()));
  }
  if (auto cursor =
          AddMutationWriteCursorDescriptor(bound_insert_->target(), &insert_default_constants_);
      !cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  if (auto indexes = AddMutationIndexWriteCursorDescriptors(bound_insert_->target());
      !indexes.has_value()) {
    return std::unexpected(std::move(indexes.error()));
  }
  if (has_replace) {
    if (auto cd = AddConflictDeleteDescriptor(target); !cd.has_value()) {
      return std::unexpected(std::move(cd.error()));
    }
  }
  if (auto autoinc = AddAutoIncrementDescriptor(target); !autoinc.has_value()) {
    return std::unexpected(std::move(autoinc.error()));
  }
  if (auto insert_src = AddInsertSourceDescriptors(); !insert_src.has_value()) {
    return std::unexpected(std::move(insert_src.error()));
  }
  auto initialization = BeginInvocationValueInitialization();
  if (!initialization.has_value()) {
    return std::unexpected(std::move(initialization.error()));
  }
  if (auto emitted = EmitInsert(); !emitted.has_value()) {
    return std::unexpected(std::move(emitted.error()));
  }
  if (auto bodies = EmitSubqueryBodies(); !bodies.has_value()) {
    return std::unexpected(std::move(bodies.error()));
  }
  if (auto caches = EmitInvocationValueInitialization(*initialization); !caches.has_value()) {
    return std::unexpected(std::move(caches.error()));
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered INSERT bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return std::move(*built);
}

LowerPlanResult PlanLowerer::RunDelete(const PhysicalDeleteMutation& delete_plan) {
  if (bound_delete_ == nullptr ||
      !std::holds_alternative<LogicalDeleteMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical DELETE plan has inconsistent ownership"));
  }
  if (bound_delete_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound DELETE does not retain a catalog"));
  }
  if (auto layout = BuildDeleteRegisterLayout(delete_plan); !layout.has_value()) {
    return std::unexpected(std::move(layout.error()));
  }
  if (auto queries = PrepareMutationQueries(); !queries.has_value()) {
    return std::unexpected(std::move(queries.error()));
  }

  const CatalogVersion version = bound_delete_->required_catalog_version();
  if (auto created = CreateStatementBuilder(version); !created.has_value()) {
    return std::unexpected(std::move(created.error()));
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
              .multi_write = delete_plan.access.kind == MutationAccessKind::TableScan,
          }),
      "unable to set DELETE execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(std::move(metadata.error()));
  }
  if (auto constants = AddBoundConstants(); !constants.has_value()) {
    return std::unexpected(std::move(constants.error()));
  }
  if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
    return std::unexpected(std::move(symbols.error()));
  }
  if (delete_plan.access.kind != MutationAccessKind::Empty) {
    if (auto read_cursor =
            AddMutationReadCursorDescriptor(bound_delete_->target(), *bound_delete_->catalog());
        !read_cursor.has_value()) {
      return std::unexpected(std::move(read_cursor.error()));
    }
    if (delete_plan.access.kind == MutationAccessKind::RowIdLookup ||
        delete_plan.collect_original_rowids) {
      if (auto write_cursor = AddMutationWriteCursorDescriptor(bound_delete_->target(), nullptr);
          !write_cursor.has_value()) {
        return std::unexpected(std::move(write_cursor.error()));
      }
    }
    if (auto indexes = AddMutationIndexWriteCursorDescriptors(bound_delete_->target());
        !indexes.has_value()) {
      return std::unexpected(std::move(indexes.error()));
    }
  }
  auto initialization = BeginInvocationValueInitialization();
  if (!initialization.has_value()) {
    return std::unexpected(std::move(initialization.error()));
  }
  if (auto emitted = EmitDelete(delete_plan); !emitted.has_value()) {
    return std::unexpected(std::move(emitted.error()));
  }
  if (auto bodies = EmitSubqueryBodies(); !bodies.has_value()) {
    return std::unexpected(std::move(bodies.error()));
  }
  if (auto caches = EmitInvocationValueInitialization(*initialization); !caches.has_value()) {
    return std::unexpected(std::move(caches.error()));
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered DELETE bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return std::move(*built);
}

LowerPlanResult PlanLowerer::RunUpdate(const PhysicalUpdateMutation& update) {
  if (bound_update_ == nullptr ||
      !std::holds_alternative<LogicalUpdateMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical UPDATE plan has inconsistent ownership"));
  }
  if (bound_update_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound UPDATE does not retain a catalog"));
  }
  if (auto layout = BuildUpdateRegisterLayout(update); !layout.has_value()) {
    return std::unexpected(std::move(layout.error()));
  }
  if (auto queries = PrepareMutationQueries(); !queries.has_value()) {
    return std::unexpected(std::move(queries.error()));
  }

  const CatalogVersion version = bound_update_->required_catalog_version();
  if (auto created = CreateStatementBuilder(version); !created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }

  const ProgramRollbackMode rollback_mode = update.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  auto update_replace = HasUpdateReplaceConflict(bound_update_->target(), *bound_update_);
  if (!update_replace.has_value()) {
    return std::unexpected(std::move(update_replace.error()));
  }
  const bool has_replace = update.access.kind != MutationAccessKind::Empty && *update_replace;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::Update, ProgramTransactionAccess::Write, rollback_mode,
          BuildMutationResultMetadata(bound_update_->target(), bound_update_->catalog(), false),
          ProgramWriteEffects{
              .multi_write = update.access.kind == MutationAccessKind::TableScan || has_replace,
              .may_abort = update.access.kind != MutationAccessKind::Empty &&
                           (bound_update_->changes_rowid() || has_replace ||
                            bound_update_->target().strict ||
                            !bound_update_->target().generated_columns.empty() ||
                            !bound_update_->target().check_constraints.empty()),
          }),
      "unable to set UPDATE execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(std::move(metadata.error()));
  }
  if (auto constants = AddBoundConstants(); !constants.has_value()) {
    return std::unexpected(std::move(constants.error()));
  }
  if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
    return std::unexpected(std::move(symbols.error()));
  }
  if (update.access.kind != MutationAccessKind::Empty) {
    if (auto read_cursor =
            AddMutationReadCursorDescriptor(bound_update_->target(), *bound_update_->catalog());
        !read_cursor.has_value()) {
      return std::unexpected(std::move(read_cursor.error()));
    }
    if (auto write_cursor = AddMutationWriteCursorDescriptor(bound_update_->target(), nullptr);
        !write_cursor.has_value()) {
      return std::unexpected(std::move(write_cursor.error()));
    }
    if (auto indexes = AddMutationIndexWriteCursorDescriptors(bound_update_->target(),
                                                              bound_update_, has_replace);
        !indexes.has_value()) {
      return std::unexpected(std::move(indexes.error()));
    }
    if (has_replace) {
      if (auto cd = AddConflictDeleteDescriptor(bound_update_->target()); !cd.has_value()) {
        return std::unexpected(std::move(cd.error()));
      }
    }
  }
  auto initialization = BeginInvocationValueInitialization();
  if (!initialization.has_value()) {
    return std::unexpected(std::move(initialization.error()));
  }
  if (auto emitted = EmitUpdate(update); !emitted.has_value()) {
    return std::unexpected(std::move(emitted.error()));
  }
  if (auto bodies = EmitSubqueryBodies(); !bodies.has_value()) {
    return std::unexpected(std::move(bodies.error()));
  }
  if (auto caches = EmitInvocationValueInitialization(*initialization); !caches.has_value()) {
    return std::unexpected(std::move(caches.error()));
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered UPDATE bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return std::move(*built);
}

LowerPlanResult PlanLowerer::RunCreateTable(const PhysicalCreateTableMutation& create) {
  if (bound_create_ == nullptr || !std::holds_alternative<LogicalCreateTableMutation>(
                                      mutation_plan_->logical_plan().payload())) {
    return std::unexpected(
        InternalFailure("physical CREATE TABLE plan has inconsistent ownership"));
  }
  if (bound_create_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound CREATE TABLE does not retain a catalog"));
  }

  constexpr std::uint32_t kCreateRegisterCount = 8;
  const std::uint32_t register_count = create.no_op ? 0U : kCreateRegisterCount;
  const CatalogVersion version = bound_create_->required_catalog_version();
  auto created = ConvertProgramResult(ProgramBuilder::Create(
                                          SchemaVersionRequirement{
                                              .schema_cookie = version.schema_cookie,
                                              .generation = version.generation,
                                          },
                                          ProgramResourceCounts{
                                              .registers = register_count,
                                              .parameters = 0,
                                          },
                                          limits_),
                                      "unable to create bytecode builder");
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  builder_.emplace(std::move(*created));

  const ProgramRollbackMode rollback_mode = create.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::CreateTable,
          create.no_op ? ProgramTransactionAccess::Read : ProgramTransactionAccess::Write,
          rollback_mode, {},
          ProgramWriteEffects{
              .multi_write = !create.no_op,
              .may_abort = !create.no_op,
          }),
      "unable to set CREATE TABLE execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(std::move(metadata.error()));
  }
  auto snapshot = ConvertProgramResult(AssumeValue(builder_).RequireDatabaseSnapshot(),
                                       "unable to require a database snapshot");
  if (!snapshot.has_value()) {
    return std::unexpected(std::move(snapshot.error()));
  }
  if (create.no_op) {
    if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
      return std::unexpected(std::move(halted.error()));
    }
  } else {
    const std::uint16_t target_db = bound_create_->database_index();
    auto schema_cursor = AddSchemaWriteCursorDescriptor(target_db);
    if (!schema_cursor.has_value()) {
      return std::unexpected(std::move(schema_cursor.error()));
    }
    schema_write_cursor_ = *schema_cursor;
    create_table_auto_index_cursors_.clear();
    create_table_auto_index_cursors_.reserve(bound_create_->auto_indexes().size());
    for (const BoundCreateAutoIndex& auto_index : bound_create_->auto_indexes()) {
      WriteCursorDescriptor index_desc{
          .root_page = RootPageNumber(0),
          .columns = {},
          .rowid_alias = std::nullopt,
          .index_columns = {},
          .key_term_count = static_cast<std::uint32_t>(auto_index.terms.size()),
          .unique = true,
          .unique_not_null = auto_index.unique_not_null,
          .pending_root = true,
          .storage = WriteCursorStorageKind::Index,
          .database_index = target_db,
      };
      index_desc.index_columns.reserve(auto_index.terms.size() + 1U);
      for (const BoundCreateIndexTerm& term : auto_index.terms) {
        auto coll = AddNamedSymbol(term.collation_name);
        if (!coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
        index_desc.index_columns.push_back(IndexColumnMetadata{
            .collation = *coll,
            .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                         : BytecodeSortOrder::Ascending,
        });
      }
      auto binary = EnsureBinarySymbol();
      if (!binary.has_value()) {
        return std::unexpected(std::move(binary.error()));
      }
      index_desc.index_columns.push_back(IndexColumnMetadata{
          .collation = *binary,
          .order = BytecodeSortOrder::Ascending,
      });
      auto added = ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(index_desc)),
                                        "unable to add CREATE TABLE autoindex write cursor");
      if (!added.has_value()) {
        return std::unexpected(std::move(added.error()));
      }
      create_table_auto_index_cursors_.push_back(*added);
    }
    if (auto emitted = EmitCreateTable(); !emitted.has_value()) {
      return std::unexpected(std::move(emitted.error()));
    }
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered CREATE TABLE bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return std::move(*built);
}

LowerPlanResult PlanLowerer::RunCreateIndex(const PhysicalCreateIndexMutation& create) {
  if (bound_create_index_ == nullptr || !std::holds_alternative<LogicalCreateIndexMutation>(
                                            mutation_plan_->logical_plan().payload())) {
    return std::unexpected(
        InternalFailure("physical CREATE INDEX plan has inconsistent ownership"));
  }
  if (bound_create_index_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound CREATE INDEX does not retain a catalog"));
  }
  const std::size_t key_register_count = bound_create_index_->terms().size() + 1U;
  if (key_register_count > std::numeric_limits<std::uint32_t>::max() - 8U) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::RegisterLimitExceeded},
                       "CREATE INDEX register count exceeds the bytecode identity range"));
  }
  const BoundMutationTarget* const virtual_target = bound_create_index_->virtual_target();
  std::uint32_t register_count = 0U;
  if (!create.no_op) {
    if (virtual_target != nullptr) {
      if (auto layout = BeginExpressionRegisterLayout(); !layout.has_value()) {
        return std::unexpected(std::move(layout.error()));
      }
      if (next_register_ < 8U) {
        next_register_ = 8U;
      }
      auto key_block = AllocateRegisters(key_register_count);
      if (!key_block.has_value()) {
        return std::unexpected(std::move(key_block.error()));
      }
      create_index_key_first_ = *key_block;
      auto row_block = AllocateRegisters(virtual_target->columns.size());
      if (!row_block.has_value()) {
        return std::unexpected(std::move(row_block.error()));
      }
      create_index_row_first_ = *row_block;
      if (auto finished = FinishRegisterLayout(); !finished.has_value()) {
        return std::unexpected(std::move(finished.error()));
      }
      register_count = static_cast<std::uint32_t>(next_register_);
    } else {
      create_index_key_first_ = RegisterId{8};
      register_count = static_cast<std::uint32_t>(8U + key_register_count);
    }
  }
  const CatalogVersion version = bound_create_index_->required_catalog_version();
  auto created = ConvertProgramResult(ProgramBuilder::Create(
                                          SchemaVersionRequirement{
                                              .schema_cookie = version.schema_cookie,
                                              .generation = version.generation,
                                          },
                                          ProgramResourceCounts{
                                              .registers = register_count,
                                              .parameters = 0,
                                          },
                                          limits_),
                                      "unable to create bytecode builder");
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  builder_.emplace(std::move(*created));

  const ProgramRollbackMode rollback_mode = create.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::CreateIndex,
          create.no_op ? ProgramTransactionAccess::Read : ProgramTransactionAccess::Write,
          rollback_mode, {},
          ProgramWriteEffects{
              .multi_write = !create.no_op,
              .may_abort = !create.no_op,
          }),
      "unable to set CREATE INDEX execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(std::move(metadata.error()));
  }
  auto snapshot = ConvertProgramResult(AssumeValue(builder_).RequireDatabaseSnapshot(),
                                       "unable to require a database snapshot");
  if (!snapshot.has_value()) {
    return std::unexpected(std::move(snapshot.error()));
  }
  if (create.no_op) {
    if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
      return std::unexpected(std::move(halted.error()));
    }
  } else {
    if (virtual_target != nullptr) {
      if (auto constants = AddBoundConstants(); !constants.has_value()) {
        return std::unexpected(std::move(constants.error()));
      }
      if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
        return std::unexpected(std::move(symbols.error()));
      }
    }
    if (auto descriptors = AddCreateIndexDescriptors(); !descriptors.has_value()) {
      return std::unexpected(std::move(descriptors.error()));
    }
    if (virtual_target == nullptr) {
      constexpr std::size_t kCreateIndexFixedInstructions = 25;
      constexpr std::size_t kCreateIndexBranchLabels = 4;
      const std::size_t key_term_count = bound_create_index_->terms().size();
      if (key_term_count >
          std::numeric_limits<std::uint32_t>::max() - kCreateIndexFixedInstructions) {
        return std::unexpected(
            ProgramFailure(ProgramError{.code = ProgramErrorCode::InstructionLimitExceeded},
                           "CREATE INDEX instruction count exceeds the bytecode identity range"));
      }
      auto instructions = ConvertProgramResult(AssumeValue(builder_).ReserveInstructionCapacity(
                                                   key_term_count + kCreateIndexFixedInstructions),
                                               "unable to reserve CREATE INDEX instructions");
      if (!instructions.has_value()) {
        return std::unexpected(std::move(instructions.error()));
      }
      auto labels =
          ConvertProgramResult(AssumeValue(builder_).ReserveLabelCapacity(kCreateIndexBranchLabels),
                               "unable to reserve CREATE INDEX branch labels");
      if (!labels.has_value()) {
        return std::unexpected(std::move(labels.error()));
      }
    }
    std::optional<EntryConstantLabels> initialization;
    if (virtual_target != nullptr) {
      auto init = BeginInvocationValueInitialization();
      if (!init.has_value()) {
        return std::unexpected(std::move(init.error()));
      }
      initialization = *init;
    }
    if (auto emitted = EmitCreateIndex(); !emitted.has_value()) {
      return std::unexpected(std::move(emitted.error()));
    }
    if (virtual_target != nullptr) {
      if (auto caches = EmitInvocationValueInitialization(initialization); !caches.has_value()) {
        return std::unexpected(std::move(caches.error()));
      }
    }
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered CREATE INDEX bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return std::move(*built);
}

LowerPlanResult PlanLowerer::RunSchemaDdl(const PhysicalSchemaDdlMutation& ddl_plan) {
  if (bound_schema_ddl_ == nullptr ||
      !std::holds_alternative<LogicalSchemaDdlMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical schema DDL plan has inconsistent ownership"));
  }
  const BoundSchemaDdl& ddl = *bound_schema_ddl_;
  if (ddl.catalog == nullptr) {
    return std::unexpected(InternalFailure("bound schema DDL does not retain a catalog"));
  }
  const CatalogVersion version = ddl.required_catalog_version;
  const std::uint32_t register_count = ddl_plan.no_op ? 0U : 10U;
  auto created = ConvertProgramResult(ProgramBuilder::Create(
                                          SchemaVersionRequirement{
                                              .schema_cookie = version.schema_cookie,
                                              .generation = version.generation,
                                          },
                                          ProgramResourceCounts{
                                              .registers = register_count,
                                              .parameters = 0,
                                          },
                                          limits_),
                                      "unable to create schema DDL bytecode builder");
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  builder_.emplace(std::move(*created));

  const ProgramRollbackMode rollback_mode = ddl_plan.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::SchemaDdl,
          ddl_plan.no_op ? ProgramTransactionAccess::Read : ProgramTransactionAccess::Write,
          rollback_mode, {},
          ProgramWriteEffects{
              .multi_write = !ddl_plan.no_op,
              .may_abort = !ddl_plan.no_op,
          }),
      "unable to set schema DDL execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(std::move(metadata.error()));
  }
  auto snapshot = ConvertProgramResult(AssumeValue(builder_).RequireDatabaseSnapshot(),
                                       "unable to require a database snapshot");
  if (!snapshot.has_value()) {
    return std::unexpected(std::move(snapshot.error()));
  }
  if (ddl_plan.no_op) {
    if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
      return std::unexpected(std::move(halted.error()));
    }
    auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                      "lowered schema DDL bytecode failed verification");
    if (!built.has_value()) {
      return std::unexpected(std::move(built.error()));
    }
    return std::move(*built);
  }

  if (ddl.kind == BoundSchemaDdlKind::CreateView || ddl.kind == BoundSchemaDdlKind::CreateTrigger) {
    auto schema_cursor = AddSchemaWriteCursorDescriptor();
    if (!schema_cursor.has_value()) {
      return std::unexpected(std::move(schema_cursor.error()));
    }
    schema_write_cursor_ = *schema_cursor;
    if (auto initialized = Append(EnsureDatabaseInitializedInstruction{});
        !initialized.has_value()) {
      return std::unexpected(std::move(initialized.error()));
    }
    auto zero_const = AddConstant(SqlValue::Integer(0));
    if (!zero_const.has_value()) {
      return std::unexpected(std::move(zero_const.error()));
    }
    if (auto loaded =
            Append(LoadConstantInstruction{.constant = *zero_const, .output = RegisterId{3}});
        !loaded.has_value()) {
      return std::unexpected(std::move(loaded.error()));
    }
    if (auto emitted =
            EmitSchemaRecord(ddl.object_type, ddl.object_name, ddl.target_name, ddl.canonical_sql);
        !emitted.has_value()) {
      return std::unexpected(std::move(emitted.error()));
    }
    if (auto incremented = Append(IncrementSchemaCookieInstruction{.output = RegisterId{7}});
        !incremented.has_value()) {
      return std::unexpected(std::move(incremented.error()));
    }
    if (auto halted = Append(HaltInstruction{}); !halted.has_value()) {
      return std::unexpected(std::move(halted.error()));
    }
  } else {
    auto nocase_sym = ConvertProgramResult(AssumeValue(builder_).AddSymbol("NOCASE"),
                                           "unable to add NOCASE symbol for DROP DDL");
    if (!nocase_sym.has_value()) {
      return std::unexpected(std::move(nocase_sym.error()));
    }
    auto cursor_id = ConvertProgramResult(
        AssumeValue(builder_).AddCursor(ReadCursorDescriptor{
            .root_page = RootPageNumber{1U},
            .storage = CursorStorageKind::RowIdTable,
            .record_field_count = 5U,
            .fields =
                {
                    CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                      .record_field = 0},
                    CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                      .record_field = 1},
                    CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                      .record_field = 2},
                },
            .index_columns = {},
        }),
        "unable to add sqlite_schema cursor for DROP DDL");
    if (!cursor_id.has_value()) {
      return std::unexpected(std::move(cursor_id.error()));
    }
    auto obj_type_const = AddConstant(SqlValue::Text(ddl.object_type));
    auto obj_name_const = AddConstant(SqlValue::Text(ddl.object_name));
    auto trig_type_const = AddConstant(SqlValue::Text("trigger"));
    if (!obj_type_const.has_value() || !obj_name_const.has_value() ||
        !trig_type_const.has_value()) {
      return std::unexpected(InternalFailure("unable to add DROP DDL constants"));
    }
    // Load target constants into regs 3, 4, 5.
    if (auto r =
            Append(LoadConstantInstruction{.constant = *obj_type_const, .output = RegisterId{3}});
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r =
            Append(LoadConstantInstruction{.constant = *obj_name_const, .output = RegisterId{4}});
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r =
            Append(LoadConstantInstruction{.constant = *trig_type_const, .output = RegisterId{5}});
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    auto candidate = CreateLabel();
    auto do_delete = CreateLabel();
    auto advance = CreateLabel();
    auto exhausted = CreateLabel();
    if (!candidate.has_value() || !do_delete.has_value() || !advance.has_value() ||
        !exhausted.has_value()) {
      return std::unexpected(InternalFailure("unable to allocate DROP DDL labels"));
    }
    if (auto r = Append(OpenMutationCursorInstruction{.cursor = *cursor_id}); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = ConvertProgramResult(AssumeValue(builder_).EmitRewind(*cursor_id, *exhausted),
                                      "unable to emit DROP DDL rewind");
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = BindLabel(*candidate); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    // Read type -> reg 0, name -> reg 1, tbl_name -> reg 2.
    for (std::uint32_t f = 0; f < 3U; ++f) {
      if (auto r = Append(ReadFieldInstruction{
              .cursor = *cursor_id, .field = CursorFieldId{f}, .output = RegisterId{f}});
          !r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
    }
    // Match 1: type == object_type AND name == object_name (NOCASE).
    auto check_second = ddl.kind == BoundSchemaDdlKind::DropView ? CreateLabel() : advance;
    if (!check_second.has_value()) {
      return std::unexpected(std::move(check_second.error()));
    }
    if (auto r = Append(CompareInstruction{
            .comparison = SqlComparison::Equal,
            .affinity = TypeAffinity::Text,
            .collation = *nocase_sym,
            .left = RegisterId{0},
            .right = RegisterId{3},
            .output = RegisterId{6},
        });
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r =
            ConvertProgramResult(AssumeValue(builder_).EmitJumpIf(
                                     RegisterId{6}, JumpCondition::IfFalseOrNull, *check_second),
                                 "unable to emit DROP type jump");
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = Append(CompareInstruction{
            .comparison = SqlComparison::Equal,
            .affinity = TypeAffinity::Text,
            .collation = *nocase_sym,
            .left = RegisterId{1},
            .right = RegisterId{4},
            .output = RegisterId{6},
        });
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = ConvertProgramResult(
            AssumeValue(builder_).EmitJumpIf(RegisterId{6}, JumpCondition::IfTrue, *do_delete),
            "unable to emit DROP name jump");
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (ddl.kind == BoundSchemaDdlKind::DropView) {
      // Match 2: type == 'trigger' AND tbl_name == view_name (auto-drop view triggers).
      if (auto r = BindLabel(*check_second); !r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      if (auto r = Append(CompareInstruction{
              .comparison = SqlComparison::Equal,
              .affinity = TypeAffinity::Text,
              .collation = *nocase_sym,
              .left = RegisterId{0},
              .right = RegisterId{5},
              .output = RegisterId{6},
          });
          !r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      if (auto r = ConvertProgramResult(AssumeValue(builder_).EmitJumpIf(
                                            RegisterId{6}, JumpCondition::IfFalseOrNull, *advance),
                                        "unable to emit DROP VIEW trigger type jump");
          !r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      if (auto r = Append(CompareInstruction{
              .comparison = SqlComparison::Equal,
              .affinity = TypeAffinity::Text,
              .collation = *nocase_sym,
              .left = RegisterId{2},
              .right = RegisterId{4},
              .output = RegisterId{6},
          });
          !r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      if (auto r = ConvertProgramResult(AssumeValue(builder_).EmitJumpIf(
                                            RegisterId{6}, JumpCondition::IfFalseOrNull, *advance),
                                        "unable to emit DROP VIEW trigger target jump");
          !r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
    } else {
      if (auto r = EmitJump(*advance); !r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
    }
    if (auto r = BindLabel(*do_delete); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = ConvertProgramResult(
            AssumeValue(builder_).EmitDeleteCurrentTable(*cursor_id, *exhausted),
            "unable to emit DROP schema row delete");
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = EmitJump(*candidate); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = BindLabel(*advance); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = ConvertProgramResult(AssumeValue(builder_).EmitNext(*cursor_id, *candidate),
                                      "unable to emit DROP schema advance");
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = BindLabel(*exhausted); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = Append(CloseCursorInstruction{.cursor = *cursor_id}); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = Append(IncrementSchemaCookieInstruction{.output = RegisterId{7}});
        !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
    if (auto r = Append(HaltInstruction{}); !r.has_value()) {
      return std::unexpected(std::move(r.error()));
    }
  }
  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered schema DDL bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
  }
  return std::move(*built);
}

LowerPlanResult PlanLowerer::RunAnalyze(const PhysicalAnalyzeMutation& analyze) {
  if (bound_analyze_ == nullptr ||
      !std::holds_alternative<LogicalAnalyzeMutation>(mutation_plan_->logical_plan().payload())) {
    return std::unexpected(InternalFailure("physical ANALYZE plan has inconsistent ownership"));
  }
  if (bound_analyze_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound ANALYZE does not retain a catalog"));
  }
  constexpr std::uint32_t kAnalyzeRegisterCount = 8;
  const CatalogVersion version = bound_analyze_->required_catalog_version();
  auto created = ConvertProgramResult(ProgramBuilder::Create(
                                          SchemaVersionRequirement{
                                              .schema_cookie = version.schema_cookie,
                                              .generation = version.generation,
                                          },
                                          ProgramResourceCounts{
                                              .registers = kAnalyzeRegisterCount,
                                              .parameters = 0,
                                          },
                                          limits_),
                                      "unable to create bytecode builder");
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  builder_.emplace(std::move(*created));

  const ProgramRollbackMode rollback_mode = analyze.atomicity == MutationAtomicity::StatementScope
                                                ? ProgramRollbackMode::StatementScope
                                                : ProgramRollbackMode::TransactionScope;
  auto metadata = ConvertProgramResult(
      AssumeValue(builder_).SetExecutionMetadata(
          ProgramStatementKind::Analyze, ProgramTransactionAccess::Write, rollback_mode, {},
          ProgramWriteEffects{
              .multi_write =
                  analyze.creates_stat1 || bound_analyze_->scope() != BoundAnalyzeScope::Database,
              .may_abort = analyze.creates_stat1 || !bound_analyze_->indexes().empty(),
          }),
      "unable to set ANALYZE execution metadata");
  if (!metadata.has_value()) {
    return std::unexpected(std::move(metadata.error()));
  }
  auto snapshot = ConvertProgramResult(AssumeValue(builder_).RequireDatabaseSnapshot(),
                                       "unable to require a database snapshot");
  if (!snapshot.has_value()) {
    return std::unexpected(std::move(snapshot.error()));
  }
  if (auto descriptors = AddAnalyzeDescriptors(analyze); !descriptors.has_value()) {
    return std::unexpected(std::move(descriptors.error()));
  }
  if (auto emitted = EmitAnalyze(analyze); !emitted.has_value()) {
    return std::unexpected(std::move(emitted.error()));
  }

  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build({}),
                                    "lowered ANALYZE bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(std::move(built.error()));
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

LoweringResult<void> PlanLowerer::SnapshotMutationRow(bool close_cursor) {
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
  for (std::size_t index = 0; index < source_snapshot_registers_.size(); ++index) {
    const RegisterId destination = source_snapshot_registers_[index];
    if (auto field = Append(ReadFieldInstruction{
            .cursor = AssumeValue(read_registers_->cursor),
            .field = CursorFieldId{static_cast<std::uint32_t>(index)},
            .output = destination,
        });
        !field.has_value()) {
      return field;
    }
  }
  const BoundMutationTarget* active_target =
      bound_update_ != nullptr ? &bound_update_->target()
                               : (bound_delete_ != nullptr ? &bound_delete_->target() : nullptr);
  if (active_target != nullptr && active_target->has_virtual_columns &&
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
  if (!write_cursor_.has_value() || !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("DELETE point mutation resources are incomplete"));
  }
  const BoundMutationTarget& target = bound_delete_->target();
  if (index_write_cursors_.size() != target.indexes.size()) {
    return std::unexpected(InternalFailure("DELETE index cursor metadata is incomplete"));
  }
  for (const MutationIndexCursor& index_cursor : index_write_cursors_) {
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
      .cursor = AssumeValue(write_cursor_),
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

LoweringResult<void> PlanLowerer::PrepareUpdateRecord(std::optional<Label> skip_row) {
  if (!update_values_first_.has_value() || !update_new_rowid_register_.has_value() ||
      !update_record_register_.has_value() || !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("UPDATE replacement resources are incomplete"));
  }
  const BoundMutationTarget& target = bound_update_->target();
  const ConflictAction conflict = bound_update_->conflict_action();
  const auto assignments = bound_update_->assignments();
  const auto rowid = EffectiveMutationExpression(
      assignments, BoundMutationField{.column = target.rowid_alias, .rowid = true});
  if (rowid.has_value()) {
    if (auto emitted = EmitExpression(*rowid, AssumeValue(update_new_rowid_register_));
        !emitted.has_value()) {
      return emitted;
    }
    if (auto integer = Append(MustBeIntegerInstruction{
            .input = AssumeValue(update_new_rowid_register_),
            .output = AssumeValue(update_new_rowid_register_),
        });
        !integer.has_value()) {
      return integer;
    }
  } else if (AssumeValue(update_new_rowid_register_) != AssumeValue(source_rowid_register_)) {
    if (auto copied = Append(CopyInstruction{
            .input = AssumeValue(source_rowid_register_),
            .output = AssumeValue(update_new_rowid_register_),
        });
        !copied.has_value()) {
      return copied;
    }
    if (auto integer = Append(MustBeIntegerInstruction{
            .input = AssumeValue(update_new_rowid_register_),
            .output = AssumeValue(update_new_rowid_register_),
        });
        !integer.has_value()) {
      return integer;
    }
  }
  for (std::size_t index = 0; index < target.columns.size(); ++index) {
    const BoundMutationColumn& column = target.columns[index];
    const RegisterId destination{AssumeValue(update_values_first_).value() +
                                 static_cast<std::uint32_t>(index)};
    if (column.generated_kind != GeneratedColumnKind::None) {
      auto null_const = EnsureNullConstant();
      if (!null_const.has_value()) {
        return std::unexpected(std::move(null_const.error()));
      }
      if (auto loaded =
              Append(LoadConstantInstruction{.constant = *null_const, .output = destination});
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
    if (auto nn = EmitNotNullChecks(target, conflict, AssumeValue(update_values_first_), true,
                                    skip_row, false);
        !nn.has_value()) {
      return nn;
    }
  }
  const bool has_generated = !target.generated_columns.empty();
  const bool preapply_affinity = target.strict || has_generated || !index_write_cursors_.empty() ||
                                 !target.check_constraints.empty();
  const TableRecordAffinityMode affinity_mode = preapply_affinity
                                                    ? TableRecordAffinityMode::AffinityPreapplied
                                                    : TableRecordAffinityMode::ApplyColumnAffinity;
  if (preapply_affinity) {
    if (auto applied =
            EmitMutationValueAffinity(target, AssumeValue(update_values_first_), has_generated);
        !applied.has_value()) {
      return applied;
    }
  }
  if (auto strict = EmitStrictTypeChecks(target, AssumeValue(update_values_first_), has_generated);
      !strict.has_value()) {
    return strict;
  }
  if (has_generated) {
    if (auto gen = EmitGeneratedColumns(target, AssumeValue(update_values_first_),
                                        AssumeValue(update_new_rowid_register_), false);
        !gen.has_value()) {
      return gen;
    }
    if (skip_row.has_value()) {
      if (auto gen_nn = EmitNotNullChecks(target, conflict, AssumeValue(update_values_first_), true,
                                          skip_row, true);
          !gen_nn.has_value()) {
        return gen_nn;
      }
    }
  }
  if (skip_row.has_value()) {
    if (auto checks = EmitCheckConstraints(target, conflict, AssumeValue(update_values_first_),
                                           AssumeValue(update_new_rowid_register_), true, skip_row);
        !checks.has_value()) {
      return checks;
    }
  }
  return Append(BuildTableRecordInstruction{
      .cursor = AssumeValue(write_cursor_),
      .first_value = AssumeValue(update_values_first_),
      .value_count = static_cast<std::uint32_t>(target.columns.size()),
      .output = AssumeValue(update_record_register_),
      .affinity_mode = affinity_mode,
  });
}

LoweringResult<void> PlanLowerer::EmitUpdatePoint(Label skip_row) {
  if (!write_cursor_.has_value() || !source_rowid_register_.has_value() ||
      !update_new_rowid_register_.has_value() || !update_record_register_.has_value()) {
    return std::unexpected(InternalFailure("UPDATE point mutation resources are incomplete"));
  }
  if (auto prepared = PrepareUpdateRecord(skip_row); !prepared.has_value()) {
    return prepared;
  }
  const BoundMutationTarget& target = bound_update_->target();
  std::optional<Label> skip_slot = skip_row;
  if (auto unique = EmitUniquenessChecks(target, bound_update_->conflict_action(),
                                         AssumeValue(update_values_first_),
                                         AssumeValue(update_new_rowid_register_),
                                         AssumeValue(source_rowid_register_), true, skip_slot);
      !unique.has_value()) {
    return unique;
  }
  for (const MutationIndexCursor& index_cursor : index_write_cursors_) {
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
  for (const MutationIndexCursor& index_cursor : index_write_cursors_) {
    if (!index_cursor.updated_by_statement) {
      continue;
    }
    const BoundIndexMaintenance& maintenance = target.indexes[index_cursor.target_index];
    if (auto mutated =
            EmitGuardedIndexMutation(target, maintenance, index_cursor.cursor,
                                     MutationIndexValueRegisters{
                                         .first_values = AssumeValue(update_values_first_),
                                         .rowid = AssumeValue(update_new_rowid_register_),
                                     },
                                     true);
        !mutated.has_value()) {
      return mutated;
    }
  }
  return Append(UpdateTableInstruction{
      .cursor = AssumeValue(write_cursor_),
      .old_rowid = AssumeValue(source_rowid_register_),
      .new_rowid = AssumeValue(update_new_rowid_register_),
      .record = AssumeValue(update_record_register_),
  });
}

LoweringResult<void> PlanLowerer::EmitPointMutation(PointMutationKind kind, Label skip_row) {
  switch (kind) {
    case PointMutationKind::Delete:
      return EmitDeletePoint();
    case PointMutationKind::Update:
      return EmitUpdatePoint(skip_row);
  }
  return std::unexpected(InternalFailure("point mutation kind is invalid"));
}

LoweringResult<void> PlanLowerer::OpenMutationWriteCursors() {
  if (!write_cursor_.has_value()) {
    return std::unexpected(InternalFailure("mutation table write cursor is missing"));
  }
  if (auto opened = Append(OpenWriteCursorInstruction{.cursor = AssumeValue(write_cursor_)});
      !opened.has_value()) {
    return opened;
  }
  for (const MutationIndexCursor& index_cursor : index_write_cursors_) {
    if (auto opened = Append(OpenWriteCursorInstruction{.cursor = index_cursor.cursor});
        !opened.has_value()) {
      return opened;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::CloseMutationWriteCursors() {
  for (const MutationIndexCursor& index_cursor : index_write_cursors_) {
    if (auto closed = Append(CloseWriteCursorInstruction{.cursor = index_cursor.cursor});
        !closed.has_value()) {
      return closed;
    }
  }
  if (!write_cursor_.has_value()) {
    return std::unexpected(InternalFailure("mutation table write cursor is missing"));
  }
  return Append(CloseWriteCursorInstruction{.cursor = AssumeValue(write_cursor_)});
}

LoweringResult<void> PlanLowerer::EmitMutationExact(const PhysicalMutationAccess& access,
                                                    PointMutationKind kind) {
  if (!access.key.has_value() || !read_registers_->cursor.has_value() ||
      !write_cursor_.has_value()) {
    return std::unexpected(InternalFailure("exact mutation access metadata is incomplete"));
  }

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(std::move(completion.error()));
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
    return std::unexpected(std::move(key.error()));
  }

  auto missing = CreateLabel();
  auto rejected = CreateLabel();
  if (!missing.has_value()) {
    return std::unexpected(std::move(missing.error()));
  }
  if (!rejected.has_value()) {
    return std::unexpected(std::move(rejected.error()));
  }
  auto sought = ConvertProgramResult(
      AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor), *key, *missing,
                                          RowIdSeekMode::Equal),
      "unable to emit exact mutation rowid seek");
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  if (auto snapshot = SnapshotMutationRow(); !snapshot.has_value()) {
    return snapshot;
  }
  if (auto residuals = EmitMutationPredicates(access.residuals, *rejected);
      !residuals.has_value()) {
    return residuals;
  }
  if (auto mutated = EmitPointMutation(kind, *rejected); !mutated.has_value()) {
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

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(std::move(completion.error()));
    }
    guard_completion = *completion;
    if (auto guards = EmitMutationPredicates(access.guards, *guard_completion);
        !guards.has_value()) {
      return guards;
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
      return std::unexpected(std::move(created.error()));
    }
    advance = *created;
  }
  if (!exhausted.has_value()) {
    return std::unexpected(std::move(exhausted.error()));
  }
  if (!candidate.has_value()) {
    return std::unexpected(std::move(candidate.error()));
  }
  auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(cursor, *exhausted),
                                      "unable to emit one-pass DELETE rewind");
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (auto bound = BindLabel(*candidate); !bound.has_value()) {
    return bound;
  }
  if (auto snapshot = SnapshotMutationRow(false); !snapshot.has_value()) {
    return snapshot;
  }
  if (advance.has_value()) {
    if (auto residuals = EmitMutationPredicates(access.residuals, *advance);
        !residuals.has_value()) {
      return residuals;
    }
  }
  auto deleted =
      ConvertProgramResult(AssumeValue(builder_).EmitDeleteCurrentTable(cursor, *exhausted),
                           "unable to emit one-pass DELETE mutation");
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error()));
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
      return std::unexpected(std::move(next.error()));
    }
  }
  if (auto bound = BindLabel(*exhausted); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = cursor}); !closed.has_value()) {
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

LoweringResult<void> PlanLowerer::EmitUpdateScan(const PhysicalMutationAccess& access) {
  if (!read_registers_->cursor.has_value() || !write_cursor_.has_value() ||
      !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("one-pass UPDATE scan resources are incomplete"));
  }
  const CursorId cursor = AssumeValue(read_registers_->cursor);

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(std::move(completion.error()));
    }
    guard_completion = *completion;
    if (auto guards = EmitMutationPredicates(access.guards, *guard_completion);
        !guards.has_value()) {
      return guards;
    }
  }

  if (auto opened = Append(OpenWriteCursorInstruction{.cursor = AssumeValue(write_cursor_)});
      !opened.has_value()) {
    return opened;
  }
  if (auto opened = Append(OpenMutationCursorInstruction{.cursor = cursor}); !opened.has_value()) {
    return opened;
  }
  auto exhausted = CreateLabel();
  auto candidate = CreateLabel();
  auto advance = CreateLabel();
  if (!exhausted.has_value()) {
    return std::unexpected(std::move(exhausted.error()));
  }
  if (!candidate.has_value()) {
    return std::unexpected(std::move(candidate.error()));
  }
  if (!advance.has_value()) {
    return std::unexpected(std::move(advance.error()));
  }
  auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(cursor, *exhausted),
                                      "unable to emit one-pass UPDATE rewind");
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (auto bound = BindLabel(*candidate); !bound.has_value()) {
    return bound;
  }
  if (auto snapshot = SnapshotMutationRow(false); !snapshot.has_value()) {
    return snapshot;
  }
  if (auto residuals = EmitMutationPredicates(access.residuals, *advance); !residuals.has_value()) {
    return residuals;
  }
  if (auto prepared = PrepareUpdateRecord(*advance); !prepared.has_value()) {
    return prepared;
  }
  if (auto updated = Append(UpdateCurrentTableInstruction{
          .cursor = cursor,
          .record = AssumeValue(update_record_register_),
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
    return std::unexpected(std::move(next.error()));
  }
  if (auto bound = BindLabel(*exhausted); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = cursor}); !closed.has_value()) {
    return closed;
  }
  if (auto closed = Append(CloseWriteCursorInstruction{.cursor = AssumeValue(write_cursor_)});
      !closed.has_value()) {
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
      if (delete_plan.collect_original_rowids) {
        return EmitCollectedMutationScan(delete_plan.access, PointMutationKind::Delete);
      }
      return EmitDeleteScan(delete_plan.access);
  }
  return std::unexpected(InternalFailure("physical DELETE access kind is invalid"));
}

LoweringResult<void> PlanLowerer::EmitCollectedMutationScan(const PhysicalMutationAccess& access,
                                                            PointMutationKind kind) {
  if (!read_registers_->cursor.has_value() || !write_cursor_.has_value() ||
      !source_rowid_register_.has_value()) {
    return std::unexpected(InternalFailure("collected mutation scan resources are incomplete"));
  }

  std::optional<Label> guard_completion;
  if (!access.guards.empty()) {
    auto completion = CreateLabel();
    if (!completion.has_value()) {
      return std::unexpected(std::move(completion.error()));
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
    return std::unexpected(std::move(collection_exhausted.error()));
  }
  if (!collection_candidate.has_value()) {
    return std::unexpected(std::move(collection_candidate.error()));
  }
  if (!collection_advance.has_value()) {
    return std::unexpected(std::move(collection_advance.error()));
  }
  auto rewound = ConvertProgramResult(
      AssumeValue(builder_).EmitRewind(AssumeValue(read_registers_->cursor), *collection_exhausted),
      "unable to emit UPDATE collection rewind");
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (auto bound = BindLabel(*collection_candidate); !bound.has_value()) {
    return bound;
  }
  if (auto snapshot = SnapshotMutationRow(); !snapshot.has_value()) {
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
  if (auto opened =
          Append(OpenReadCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !opened.has_value()) {
    return opened;
  }
  auto sought = ConvertProgramResult(
      AssumeValue(builder_).EmitSeekRowId(AssumeValue(read_registers_->cursor),
                                          AssumeValue(source_rowid_register_),
                                          *collection_exhausted, RowIdSeekMode::Greater),
      "unable to emit UPDATE collection advance");
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  if (auto jumped = EmitJump(*collection_candidate); !jumped.has_value()) {
    return jumped;
  }

  if (auto bound = BindLabel(*collection_exhausted); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = AssumeValue(read_registers_->cursor)});
      !closed.has_value()) {
    return closed;
  }

  auto no_matches = CreateLabel();
  auto mutation_loop = CreateLabel();
  auto missing_row = CreateLabel();
  auto list_advance = CreateLabel();
  if (!no_matches.has_value()) {
    return std::unexpected(std::move(no_matches.error()));
  }
  if (!mutation_loop.has_value()) {
    return std::unexpected(std::move(mutation_loop.error()));
  }
  if (!missing_row.has_value()) {
    return std::unexpected(std::move(missing_row.error()));
  }
  if (!list_advance.has_value()) {
    return std::unexpected(std::move(list_advance.error()));
  }
  auto list_rewound = ConvertProgramResult(
      AssumeValue(builder_).EmitRewindRowIdList(AssumeValue(source_rowid_register_), *no_matches),
      "unable to rewind collected mutation rowids");
  if (!list_rewound.has_value()) {
    return std::unexpected(std::move(list_rewound.error()));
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
    return std::unexpected(std::move(row_sought.error()));
  }
  if (auto snapshot = SnapshotMutationRow(); !snapshot.has_value()) {
    return snapshot;
  }
  if (auto mutated = EmitPointMutation(kind, *list_advance); !mutated.has_value()) {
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
    return std::unexpected(std::move(next.error()));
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
      if (update.collect_original_rowids) {
        return EmitCollectedMutationScan(update.access, PointMutationKind::Update);
      }
      return EmitUpdateScan(update.access);
  }
  return std::unexpected(InternalFailure("physical UPDATE access kind is invalid"));
}

LoweringResult<void> PlanLowerer::EmitSchemaRecord(std::string_view type_name,
                                                   std::string_view object_name,
                                                   std::string_view table_name,
                                                   std::optional<std::string_view> canonical_sql) {
  if (!schema_write_cursor_.has_value() || type_name.empty() || object_name.empty() ||
      table_name.empty() || (canonical_sql.has_value() && canonical_sql->empty())) {
    return std::unexpected(InternalFailure("schema record metadata is incomplete"));
  }
  auto type = AddConstant(SqlValue::Text(std::string{type_name}));
  if (!type.has_value()) {
    return std::unexpected(std::move(type.error()));
  }
  auto name = AddConstant(SqlValue::Text(std::string{object_name}));
  if (!name.has_value()) {
    return std::unexpected(std::move(name.error()));
  }
  auto table = AddConstant(SqlValue::Text(std::string{table_name}));
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  auto sql = canonical_sql.has_value() ? AddConstant(SqlValue::Text(std::string{*canonical_sql}))
                                       : AddConstant(SqlValue{});
  if (!sql.has_value()) {
    return std::unexpected(std::move(sql.error()));
  }
  auto null_rowid = AddConstant(SqlValue{});
  if (!null_rowid.has_value()) {
    return std::unexpected(std::move(null_rowid.error()));
  }
  const std::array loads{
      LoadConstantInstruction{.constant = AssumeValue(type), .output = RegisterId{0}},
      LoadConstantInstruction{.constant = AssumeValue(name), .output = RegisterId{1}},
      LoadConstantInstruction{.constant = AssumeValue(table), .output = RegisterId{2}},
      LoadConstantInstruction{.constant = AssumeValue(sql), .output = RegisterId{4}},
      LoadConstantInstruction{.constant = AssumeValue(null_rowid), .output = RegisterId{5}},
  };
  for (const LoadConstantInstruction& load : loads) {
    if (auto loaded = Append(load); !loaded.has_value()) {
      return loaded;
    }
  }
  const WriteCursorId schema_cursor = AssumeValue(schema_write_cursor_);
  if (auto opened = Append(OpenWriteCursorInstruction{.cursor = schema_cursor});
      !opened.has_value()) {
    return opened;
  }
  if (auto rowid = Append(ResolveInsertRowIdInstruction{
          .cursor = schema_cursor,
          .input = RegisterId{5},
          .output = RegisterId{5},
      });
      !rowid.has_value()) {
    return rowid;
  }
  if (auto record = Append(BuildTableRecordInstruction{
          .cursor = schema_cursor,
          .first_value = RegisterId{0},
          .value_count = 5,
          .output = RegisterId{6},
      });
      !record.has_value()) {
    return record;
  }
  if (auto inserted = Append(InsertTableInstruction{
          .cursor = schema_cursor,
          .rowid = RegisterId{5},
          .record = RegisterId{6},
      });
      !inserted.has_value()) {
    return inserted;
  }
  if (auto closed = Append(CloseWriteCursorInstruction{.cursor = schema_cursor});
      !closed.has_value()) {
    return closed;
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitCreateTable() {
  if (bound_create_->table_name().empty() || bound_create_->canonical_sql().empty()) {
    return std::unexpected(InternalFailure("CREATE TABLE metadata is incomplete"));
  }
  const std::uint16_t target_db = bound_create_->database_index();
  if (auto ensured = Append(EnsureDatabaseInitializedInstruction{.database_index = target_db});
      !ensured.has_value()) {
    return ensured;
  }
  if (auto root =
          Append(CreateTableRootInstruction{.output = RegisterId{3}, .database_index = target_db});
      !root.has_value()) {
    return root;
  }
  if (auto schema = EmitSchemaRecord("table", bound_create_->table_name(),
                                     bound_create_->table_name(), bound_create_->canonical_sql());
      !schema.has_value()) {
    return schema;
  }
  const auto auto_indexes = bound_create_->auto_indexes();
  if (create_table_auto_index_cursors_.size() != auto_indexes.size()) {
    return std::unexpected(InternalFailure("CREATE TABLE autoindex cursor metadata is incomplete"));
  }
  for (std::size_t idx = 0; idx < auto_indexes.size(); ++idx) {
    if (auto root = Append(CreateIndexRootInstruction{
            .cursor = create_table_auto_index_cursors_[idx],
            .output = RegisterId{3},
            .database_index = target_db,
        });
        !root.has_value()) {
      return root;
    }
    if (auto closed =
            Append(CloseWriteCursorInstruction{.cursor = create_table_auto_index_cursors_[idx]});
        !closed.has_value()) {
      return closed;
    }
    if (auto schema = EmitSchemaRecord("index", auto_indexes[idx].name, bound_create_->table_name(),
                                       std::nullopt);
        !schema.has_value()) {
      return schema;
    }
  }
  if (bound_create_->creates_sqlite_sequence()) {
    if (auto root = Append(
            CreateTableRootInstruction{.output = RegisterId{3}, .database_index = target_db});
        !root.has_value()) {
      return root;
    }
    if (auto schema = EmitSchemaRecord("table", "sqlite_sequence", "sqlite_sequence",
                                       "CREATE TABLE sqlite_sequence(name,seq)");
        !schema.has_value()) {
      return schema;
    }
  }
  if (auto cookie = Append(
          IncrementSchemaCookieInstruction{.output = RegisterId{7}, .database_index = target_db});
      !cookie.has_value()) {
    return cookie;
  }
  return Append(HaltInstruction{});
}

LoweringResult<void> PlanLowerer::EmitCreateIndex() {
  if (!create_index_table_cursor_.has_value() || !schema_write_cursor_.has_value() ||
      !create_index_write_cursor_.has_value() || !create_index_sorter_.has_value() ||
      bound_create_index_->index_name().empty() || bound_create_index_->table_name().empty() ||
      bound_create_index_->canonical_sql().empty()) {
    return std::unexpected(InternalFailure("CREATE INDEX lowering resources are incomplete"));
  }
  const std::uint16_t target_db = bound_create_index_->database_index();
  const std::span<const BoundCreateIndexTerm> terms = bound_create_index_->terms();
  const auto key_count = static_cast<std::uint32_t>(terms.size());
  constexpr RegisterId kRootPage{3};
  constexpr RegisterId kSchemaCookie{7};
  const RegisterId kFirstKey = create_index_key_first_.value_or(RegisterId{8});
  const CursorId table_cursor = AssumeValue(create_index_table_cursor_);
  const WriteCursorId index_cursor = AssumeValue(create_index_write_cursor_);
  const SorterId sorter = AssumeValue(create_index_sorter_);
  const BoundMutationTarget* const virtual_target = bound_create_index_->virtual_target();

  if (auto root = Append(CreateIndexRootInstruction{
          .cursor = index_cursor,
          .output = kRootPage,
          .database_index = target_db,
      });
      !root.has_value()) {
    return root;
  }
  if (auto schema =
          EmitSchemaRecord("index", bound_create_index_->index_name(),
                           bound_create_index_->table_name(), bound_create_index_->canonical_sql());
      !schema.has_value()) {
    return schema;
  }

  if (auto opened = Append(OpenSorterInstruction{.sorter = sorter}); !opened.has_value()) {
    return opened;
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = table_cursor});
      !opened.has_value()) {
    return opened;
  }
  auto exhausted = CreateLabel();
  auto loop = CreateLabel();
  if (!exhausted.has_value()) {
    return std::unexpected(std::move(exhausted.error()));
  }
  if (!loop.has_value()) {
    return std::unexpected(std::move(loop.error()));
  }
  auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(table_cursor, *exhausted),
                                      "unable to emit CREATE INDEX table rewind");
  if (!rewound.has_value()) {
    return std::unexpected(std::move(rewound.error()));
  }
  if (auto bound = BindLabel(*loop); !bound.has_value()) {
    return bound;
  }
  const RegisterId rowid{kFirstKey.value() + key_count};
  if (auto read = Append(ReadRowIdInstruction{
          .cursor = table_cursor,
          .output = rowid,
      });
      !read.has_value()) {
    return read;
  }
  if (virtual_target != nullptr && create_index_row_first_.has_value()) {
    const RegisterId row_first = *create_index_row_first_;
    for (std::size_t col_idx = 0; col_idx < virtual_target->columns.size(); ++col_idx) {
      const RegisterId col_reg{row_first.value() + static_cast<std::uint32_t>(col_idx)};
      if (auto field = Append(ReadFieldInstruction{
              .cursor = table_cursor,
              .field = CursorFieldId{static_cast<std::uint32_t>(col_idx)},
              .output = col_reg,
              .missing_value_affinity = virtual_target->columns[col_idx].affinity,
          });
          !field.has_value()) {
        return field;
      }
      if (virtual_target->columns[col_idx].generated_kind != GeneratedColumnKind::Virtual &&
          virtual_target->columns[col_idx].affinity == TypeAffinity::Real) {
        if (auto real = Append(RealAffinityInstruction{.input = col_reg, .output = col_reg});
            !real.has_value()) {
          return real;
        }
      }
    }
    if (auto gen = EmitGeneratedColumns(*virtual_target, row_first, rowid, true);
        !gen.has_value()) {
      return gen;
    }
    std::optional<Label> skip_row;
    if (const auto partial_pred = bound_create_index_->partial_predicate();
        partial_pred.has_value()) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(std::move(label.error()));
      }
      skip_row = *label;
      if (auto guard =
              EmitPartialIndexGuard(*virtual_target, *partial_pred, row_first, rowid, *skip_row);
          !guard.has_value()) {
        return guard;
      }
    }
    for (std::size_t index = 0; index < terms.size(); ++index) {
      const RegisterId output{kFirstKey.value() + static_cast<std::uint32_t>(index)};
      const RegisterId src =
          terms[index].rowid ? rowid
                             : RegisterId{row_first.value() +
                                          static_cast<std::uint32_t>(terms[index].column.value)};
      if (auto copied = Append(CopyInstruction{.input = src, .output = output});
          !copied.has_value()) {
        return copied;
      }
    }
    if (auto inserted = Append(InsertSorterInstruction{
            .sorter = sorter,
            .first_value = kFirstKey,
            .value_count = key_count + 1U,
        });
        !inserted.has_value()) {
      return inserted;
    }
    if (skip_row.has_value()) {
      if (auto bound = BindLabel(*skip_row); !bound.has_value()) {
        return bound;
      }
    }
  } else {
    for (std::size_t index = 0; index < terms.size(); ++index) {
      const RegisterId output{kFirstKey.value() + static_cast<std::uint32_t>(index)};
      if (auto field = Append(ReadFieldInstruction{
              .cursor = table_cursor,
              .field = CursorFieldId{static_cast<std::uint32_t>(index)},
              .output = output,
              .missing_value_affinity = terms[index].affinity,
          });
          !field.has_value()) {
        return field;
      }
    }
    if (auto inserted = Append(InsertSorterInstruction{
            .sorter = sorter,
            .first_value = kFirstKey,
            .value_count = key_count + 1U,
        });
        !inserted.has_value()) {
      return inserted;
    }
  }
  auto next = ConvertProgramResult(AssumeValue(builder_).EmitNext(table_cursor, *loop),
                                   "unable to emit CREATE INDEX table advance");
  if (!next.has_value()) {
    return std::unexpected(std::move(next.error()));
  }
  if (auto bound = BindLabel(*exhausted); !bound.has_value()) {
    return bound;
  }
  auto complete = CreateLabel();
  auto drain = CreateLabel();
  if (!complete.has_value()) {
    return std::unexpected(std::move(complete.error()));
  }
  if (!drain.has_value()) {
    return std::unexpected(std::move(drain.error()));
  }
  auto sorted = ConvertProgramResult(AssumeValue(builder_).EmitRewindSorter(sorter, *complete),
                                     "unable to emit CREATE INDEX sorter rewind");
  if (!sorted.has_value()) {
    return std::unexpected(std::move(sorted.error()));
  }
  if (auto bound = BindLabel(*drain); !bound.has_value()) {
    return bound;
  }
  if (auto inserted = Append(InsertSorterIndexInstruction{.sorter = sorter});
      !inserted.has_value()) {
    return inserted;
  }
  auto advanced = ConvertProgramResult(AssumeValue(builder_).EmitNextSorter(sorter, *drain),
                                       "unable to emit CREATE INDEX sorter advance");
  if (!advanced.has_value()) {
    return std::unexpected(std::move(advanced.error()));
  }
  if (auto bound = BindLabel(*complete); !bound.has_value()) {
    return bound;
  }
  if (auto closed = Append(CloseCursorInstruction{.cursor = table_cursor}); !closed.has_value()) {
    return closed;
  }
  if (auto closed = Append(CloseWriteCursorInstruction{.cursor = index_cursor});
      !closed.has_value()) {
    return closed;
  }
  if (auto closed = Append(CloseSorterInstruction{.sorter = sorter}); !closed.has_value()) {
    return closed;
  }
  if (auto cookie = Append(
          IncrementSchemaCookieInstruction{.output = kSchemaCookie, .database_index = target_db});
      !cookie.has_value()) {
    return cookie;
  }
  return Append(HaltInstruction{});
}

LoweringResult<void> PlanLowerer::EmitStat1Record(std::string_view table_name,
                                                  std::optional<std::string_view> index_name) {
  if (!stat1_write_cursor_.has_value() || table_name.empty()) {
    return std::unexpected(InternalFailure("sqlite_stat1 record metadata is incomplete"));
  }
  auto table = AddConstant(SqlValue::Text(std::string{table_name}));
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  LoweringResult<ConstantId> index = index_name.has_value()
                                         ? AddConstant(SqlValue::Text(std::string{*index_name}))
                                         : EnsureNullConstant();
  if (!index.has_value()) {
    return std::unexpected(std::move(index.error()));
  }
  auto null_rowid = EnsureNullConstant();
  if (!null_rowid.has_value()) {
    return std::unexpected(std::move(null_rowid.error()));
  }
  auto skip = CreateLabel();
  if (!skip.has_value()) {
    return std::unexpected(std::move(skip.error()));
  }
  if (auto jumped = EmitJumpIf(RegisterId{2}, JumpCondition::IfNull, *skip); !jumped.has_value()) {
    return jumped;
  }
  const std::array loads{
      LoadConstantInstruction{.constant = *table, .output = RegisterId{0}},
      LoadConstantInstruction{.constant = *index, .output = RegisterId{1}},
      LoadConstantInstruction{.constant = *null_rowid, .output = RegisterId{3}},
  };
  for (const LoadConstantInstruction& load : loads) {
    if (auto loaded = Append(load); !loaded.has_value()) {
      return loaded;
    }
  }
  const WriteCursorId cursor = AssumeValue(stat1_write_cursor_);
  if (auto rowid = Append(ResolveInsertRowIdInstruction{
          .cursor = cursor,
          .input = RegisterId{3},
          .output = RegisterId{3},
      });
      !rowid.has_value()) {
    return rowid;
  }
  if (auto record = Append(BuildTableRecordInstruction{
          .cursor = cursor,
          .first_value = RegisterId{0},
          .value_count = 3,
          .output = RegisterId{4},
      });
      !record.has_value()) {
    return record;
  }
  if (auto inserted = Append(InsertTableInstruction{
          .cursor = cursor,
          .rowid = RegisterId{3},
          .record = RegisterId{4},
      });
      !inserted.has_value()) {
    return inserted;
  }
  return BindLabel(*skip);
}

LoweringResult<void> PlanLowerer::EmitAnalyze(const PhysicalAnalyzeMutation& analyze) {
  if (!stat1_write_cursor_.has_value() ||
      analyze_index_cursors_.size() != bound_analyze_->indexes().size() ||
      analyze_table_cursors_.size() != bound_analyze_->tables().size()) {
    return std::unexpected(InternalFailure("ANALYZE lowering resources are incomplete"));
  }
  const WriteCursorId stat1_cursor = AssumeValue(stat1_write_cursor_);
  if (analyze.creates_stat1) {
    if (!schema_write_cursor_.has_value()) {
      return std::unexpected(InternalFailure("ANALYZE schema cursor is missing"));
    }
    if (auto root = Append(CreateTableRootInstruction{
            .cursor = stat1_cursor,
            .output = RegisterId{3},
        });
        !root.has_value()) {
      return root;
    }
    if (auto schema = EmitSchemaRecord("table", "sqlite_stat1", "sqlite_stat1",
                                       "CREATE TABLE sqlite_stat1(tbl,idx,stat)");
        !schema.has_value()) {
      return schema;
    }
  } else {
    if (auto opened = Append(OpenWriteCursorInstruction{.cursor = stat1_cursor});
        !opened.has_value()) {
      return opened;
    }
  }

  Stat1ClearScope clear_scope = Stat1ClearScope::Database;
  std::optional<RegisterId> clear_name;
  if (bound_analyze_->scope() != BoundAnalyzeScope::Database) {
    auto name = AddConstant(SqlValue::Text(std::string{bound_analyze_->scope_name()}));
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    if (auto loaded = Append(LoadConstantInstruction{
            .constant = *name,
            .output = RegisterId{0},
        });
        !loaded.has_value()) {
      return loaded;
    }
    clear_name = RegisterId{0};
    clear_scope = bound_analyze_->scope() == BoundAnalyzeScope::Table ? Stat1ClearScope::Table
                                                                      : Stat1ClearScope::Index;
  }
  if (auto cleared = Append(ClearStat1Instruction{
          .cursor = stat1_cursor,
          .scope = clear_scope,
          .name = clear_name,
      });
      !cleared.has_value()) {
    return cleared;
  }

  for (std::size_t index = 0; index < bound_analyze_->indexes().size(); ++index) {
    const BoundAnalyzeIndex& metadata = bound_analyze_->indexes()[index];
    const Stat1IndexPolicy policy = metadata.primary_without_rowid
                                        ? Stat1IndexPolicy::PrimaryWithoutRowid
                                    : metadata.unique_not_null ? Stat1IndexPolicy::UniqueNotNull
                                    : metadata.unique          ? Stat1IndexPolicy::UniqueNullable
                                                               : Stat1IndexPolicy::Ordinary;
    if (auto computed = Append(ComputeIndexStat1Instruction{
            .cursor = analyze_index_cursors_[index],
            .key_term_count = metadata.key_term_count,
            .emit_empty = metadata.partial,
            .policy = policy,
            .output = RegisterId{2},
        });
        !computed.has_value()) {
      return computed;
    }
    if (auto inserted = EmitStat1Record(metadata.table_name, metadata.index_name);
        !inserted.has_value()) {
      return inserted;
    }
  }
  for (std::size_t table = 0; table < bound_analyze_->tables().size(); ++table) {
    const BoundAnalyzeTable& metadata = bound_analyze_->tables()[table];
    if (auto computed = Append(ComputeTableStat1Instruction{
            .cursor = analyze_table_cursors_[table],
            .output = RegisterId{2},
        });
        !computed.has_value()) {
      return computed;
    }
    if (auto inserted = EmitStat1Record(metadata.table_name, std::nullopt); !inserted.has_value()) {
      return inserted;
    }
  }
  if (auto closed = Append(CloseWriteCursorInstruction{.cursor = stat1_cursor});
      !closed.has_value()) {
    return closed;
  }
  if (analyze.creates_stat1) {
    if (auto cookie = Append(IncrementSchemaCookieInstruction{.output = RegisterId{7}});
        !cookie.has_value()) {
      return cookie;
    }
  }
  return Append(HaltInstruction{});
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
  if (!mutation_index_key_first_.has_value() || index.terms.empty() ||
      index.terms.size() > mutation_index_key_capacity_) {
    return std::unexpected(InternalFailure("mutation index key register block is invalid"));
  }
  for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
    const BoundIndexTerm& term = index.terms[term_index];
    const RegisterId destination{AssumeValue(mutation_index_key_first_).value() +
                                 static_cast<std::uint32_t>(term_index)};
    RegisterId source = registers.rowid;
    if (term.column.has_value()) {
      const std::optional<std::uint32_t> column_index = TargetColumnIndex(target, *term.column);
      if (!column_index.has_value()) {
        return std::unexpected(InternalFailure("index maintenance term targets an unknown column"));
      }
      if (registers.first_values.has_value()) {
        source =
            RegisterId{registers.first_values->value() + static_cast<std::uint32_t>(*column_index)};
      } else {
        const std::optional<RegisterId> source_register = SourceColumnRegister(*term.column);
        if (!source_register.has_value()) {
          return std::unexpected(
              InternalFailure("index maintenance term has no source snapshot column"));
        }
        source = *source_register;
      }
    } else if (!term.rowid) {
      return std::unexpected(InternalFailure("index maintenance term has no physical source"));
    }
    if (auto copied = Append(CopyInstruction{
            .input = source,
            .output = destination,
        });
        !copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
  }
  return static_cast<std::uint32_t>(index.terms.size());
}

LoweringResult<void> PlanLowerer::EmitInsert() {
  if (!write_cursor_.has_value() || !insert_values_first_.has_value() ||
      !insert_rowid_register_.has_value() || !insert_record_register_.has_value()) {
    return std::unexpected(InternalFailure("INSERT lowering resources are incomplete"));
  }
  const BoundMutationTarget& target = bound_insert_->target();
  if (insert_default_constants_.size() != target.columns.size() ||
      index_write_cursors_.size() != target.indexes.size()) {
    return std::unexpected(InternalFailure("INSERT descriptor metadata is incomplete"));
  }

  const auto open_all_write_cursors = [&]() -> LoweringResult<void> {
    if (auto opened = OpenMutationWriteCursors(); !opened.has_value()) {
      return opened;
    }
    if (sequence_write_cursor_.has_value()) {
      if (auto opened = Append(OpenWriteCursorInstruction{.cursor = *sequence_write_cursor_});
          !opened.has_value()) {
        return opened;
      }
      if (auto loaded = Append(LoadAutoIncrementInstruction{
              .sequence_cursor = *sequence_write_cursor_,
              .table_name = AssumeValue(autoinc_table_name_constant_),
              .first_output = AssumeValue(autoinc_state_first_),
          });
          !loaded.has_value()) {
        return loaded;
      }
    }
    return {};
  };

  const auto close_all_write_cursors = [&]() -> LoweringResult<void> {
    if (sequence_write_cursor_.has_value()) {
      if (auto stored = Append(StoreAutoIncrementInstruction{
              .sequence_cursor = *sequence_write_cursor_,
              .table_name = AssumeValue(autoinc_table_name_constant_),
              .first_state = AssumeValue(autoinc_state_first_),
          });
          !stored.has_value()) {
        return stored;
      }
      if (auto closed = Append(CloseWriteCursorInstruction{.cursor = *sequence_write_cursor_});
          !closed.has_value()) {
        return closed;
      }
    }
    return CloseMutationWriteCursors();
  };

  if (const auto source_query = bound_insert_->source_query(); source_query.has_value()) {
    if (!insert_source_relation_.has_value() || !insert_source_cursor_.has_value()) {
      return std::unexpected(InternalFailure("INSERT SELECT relation descriptors are missing"));
    }
    const RelationId source_relation = *insert_source_relation_;
    const CursorId source_cursor = *insert_source_cursor_;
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
      return std::unexpected(std::move(done.error()));
    }
    if (!row_loop.has_value()) {
      return std::unexpected(std::move(row_loop.error()));
    }
    if (!skip_row.has_value()) {
      return std::unexpected(std::move(skip_row.error()));
    }
    auto rewound = ConvertProgramResult(AssumeValue(builder_).EmitRewind(source_cursor, *done),
                                        "unable to emit INSERT SELECT source rewind");
    if (!rewound.has_value()) {
      return std::unexpected(std::move(rewound.error()));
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
      RegisterId dest = AssumeValue(insert_rowid_register_);
      if (!fields[idx].target.rowid) {
        const std::optional<std::uint32_t> col_idx =
            TargetColumnIndex(target, AssumeValue(fields[idx].target.column));
        if (!col_idx.has_value()) {
          return std::unexpected(InternalFailure("INSERT SELECT target column is out of range"));
        }
        dest = RegisterId{AssumeValue(insert_values_first_).value() + *col_idx};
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
      return std::unexpected(std::move(next.error()));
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

}  // namespace modern_sqlite::lowering_detail
