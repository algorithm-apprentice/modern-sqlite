#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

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
    mut_->schema_write_cursor = *schema_cursor;
    mut_->create_table_auto_index_cursors.clear();
    mut_->create_table_auto_index_cursors.reserve(bound_create_->auto_indexes().size());
    const bool is_without_rowid = bound_create_->without_rowid();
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
          .without_rowid_index = is_without_rowid,
          .storage = WriteCursorStorageKind::Index,
          .database_index = target_db,
      };
      index_desc.index_columns.reserve(auto_index.terms.size() + (is_without_rowid ? 0U : 1U));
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
      if (!is_without_rowid) {
        auto binary = EnsureBinarySymbol();
        if (!binary.has_value()) {
          return std::unexpected(std::move(binary.error()));
        }
        index_desc.index_columns.push_back(IndexColumnMetadata{
            .collation = *binary,
            .order = BytecodeSortOrder::Ascending,
        });
      }
      auto added = ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(index_desc)),
                                        "unable to add CREATE TABLE autoindex write cursor");
      if (!added.has_value()) {
        return std::unexpected(std::move(added.error()));
      }
      mut_->create_table_auto_index_cursors.push_back(*added);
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
  const bool is_without_rowid = bound_create_index_->without_rowid();
  const std::size_t key_register_count =
      bound_create_index_->terms().size() +
      (is_without_rowid ? bound_create_index_->suffix_terms().size() : 1U);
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
      mut_->create_index_key_first = *key_block;
      auto row_block = AllocateRegisters(virtual_target->columns.size());
      if (!row_block.has_value()) {
        return std::unexpected(std::move(row_block.error()));
      }
      mut_->create_index_row_first = *row_block;
      if (auto finished = FinishRegisterLayout(); !finished.has_value()) {
        return std::unexpected(std::move(finished.error()));
      }
      register_count = static_cast<std::uint32_t>(next_register_);
    } else {
      mut_->create_index_key_first = RegisterId{8};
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
      const std::size_t key_term_count = key_register_count;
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
    mut_->schema_write_cursor = *schema_cursor;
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

LoweringResult<void> PlanLowerer::EmitSchemaRecord(std::string_view type_name,
                                                   std::string_view object_name,
                                                   std::string_view table_name,
                                                   std::optional<std::string_view> canonical_sql) {
  if (!mut_->schema_write_cursor.has_value() || type_name.empty() || object_name.empty() ||
      table_name.empty() || (canonical_sql.has_value() && canonical_sql->empty())) {
    return std::unexpected(InternalFailure("schema record metadata is incomplete"));
  }
  auto type = AddConstant(SqlValue::Text(Utf8View{type_name}));
  if (!type.has_value()) {
    return std::unexpected(std::move(type.error()));
  }
  auto name = AddConstant(SqlValue::Text(Utf8View{object_name}));
  if (!name.has_value()) {
    return std::unexpected(std::move(name.error()));
  }
  auto table = AddConstant(SqlValue::Text(Utf8View{table_name}));
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  auto sql = canonical_sql.has_value() ? AddConstant(SqlValue::Text(Utf8View{*canonical_sql}))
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
  const WriteCursorId schema_cursor = AssumeValue(mut_->schema_write_cursor);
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
  const auto auto_indexes = bound_create_->auto_indexes();
  if (mut_->create_table_auto_index_cursors.size() != auto_indexes.size()) {
    return std::unexpected(InternalFailure("CREATE TABLE autoindex cursor metadata is incomplete"));
  }
  if (bound_create_->without_rowid()) {
    std::optional<std::size_t> pk_index;
    for (std::size_t idx = 0; idx < auto_indexes.size(); ++idx) {
      if (auto_indexes[idx].is_primary_key) {
        pk_index = idx;
        break;
      }
    }
    if (!pk_index.has_value()) {
      return std::unexpected(InternalFailure("WITHOUT ROWID CREATE TABLE is missing primary key"));
    }
    if (auto root = Append(CreateIndexRootInstruction{
            .cursor = mut_->create_table_auto_index_cursors[*pk_index],
            .output = RegisterId{3},
            .database_index = target_db,
        });
        !root.has_value()) {
      return root;
    }
    if (auto closed = Append(CloseWriteCursorInstruction{
            .cursor = mut_->create_table_auto_index_cursors[*pk_index]});
        !closed.has_value()) {
      return closed;
    }
    if (auto schema = EmitSchemaRecord("table", bound_create_->table_name(),
                                       bound_create_->table_name(), bound_create_->canonical_sql());
        !schema.has_value()) {
      return schema;
    }
    for (std::size_t idx = 0; idx < auto_indexes.size(); ++idx) {
      if (idx == *pk_index) {
        continue;
      }
      if (auto root = Append(CreateIndexRootInstruction{
              .cursor = mut_->create_table_auto_index_cursors[idx],
              .output = RegisterId{3},
              .database_index = target_db,
          });
          !root.has_value()) {
        return root;
      }
      if (auto closed = Append(
              CloseWriteCursorInstruction{.cursor = mut_->create_table_auto_index_cursors[idx]});
          !closed.has_value()) {
        return closed;
      }
      if (auto schema = EmitSchemaRecord("index", auto_indexes[idx].name,
                                         bound_create_->table_name(), std::nullopt);
          !schema.has_value()) {
        return schema;
      }
    }
  } else {
    if (auto root = Append(
            CreateTableRootInstruction{.output = RegisterId{3}, .database_index = target_db});
        !root.has_value()) {
      return root;
    }
    if (auto schema = EmitSchemaRecord("table", bound_create_->table_name(),
                                       bound_create_->table_name(), bound_create_->canonical_sql());
        !schema.has_value()) {
      return schema;
    }
    for (std::size_t idx = 0; idx < auto_indexes.size(); ++idx) {
      if (auto root = Append(CreateIndexRootInstruction{
              .cursor = mut_->create_table_auto_index_cursors[idx],
              .output = RegisterId{3},
              .database_index = target_db,
          });
          !root.has_value()) {
        return root;
      }
      if (auto closed = Append(
              CloseWriteCursorInstruction{.cursor = mut_->create_table_auto_index_cursors[idx]});
          !closed.has_value()) {
        return closed;
      }
      if (auto schema = EmitSchemaRecord("index", auto_indexes[idx].name,
                                         bound_create_->table_name(), std::nullopt);
          !schema.has_value()) {
        return schema;
      }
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
  if (!mut_->create_index_table_cursor.has_value() || !mut_->schema_write_cursor.has_value() ||
      !mut_->create_index_write_cursor.has_value() || !mut_->create_index_sorter.has_value() ||
      bound_create_index_->index_name().empty() || bound_create_index_->table_name().empty() ||
      bound_create_index_->canonical_sql().empty()) {
    return std::unexpected(InternalFailure("CREATE INDEX lowering resources are incomplete"));
  }
  const std::uint16_t target_db = bound_create_index_->database_index();
  const bool is_without_rowid = bound_create_index_->without_rowid();
  const std::span<const BoundCreateIndexTerm> terms = bound_create_index_->terms();
  const std::span<const BoundCreateIndexTerm> suffix_terms = bound_create_index_->suffix_terms();
  const auto key_count = static_cast<std::uint32_t>(terms.size());
  const auto total_fields =
      static_cast<std::uint32_t>(terms.size() + (is_without_rowid ? suffix_terms.size() : 1U));
  constexpr RegisterId kRootPage{3};
  constexpr RegisterId kSchemaCookie{7};
  const RegisterId kFirstKey = mut_->create_index_key_first.value_or(RegisterId{8});
  const CursorId table_cursor = AssumeValue(mut_->create_index_table_cursor);
  const WriteCursorId index_cursor = AssumeValue(mut_->create_index_write_cursor);
  const SorterId sorter = AssumeValue(mut_->create_index_sorter);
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
  const RegisterId rowid{is_without_rowid ? kFirstKey.value() : (kFirstKey.value() + key_count)};
  if (!is_without_rowid) {
    if (auto read = Append(ReadRowIdInstruction{
            .cursor = table_cursor,
            .output = rowid,
        });
        !read.has_value()) {
      return read;
    }
  }
  if (virtual_target != nullptr && mut_->create_index_row_first.has_value()) {
    const RegisterId row_first = *mut_->create_index_row_first;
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
      if (const std::optional<BoundExpressionId> term_expr = terms[index].expression;
          term_expr.has_value()) {
        const auto saved_binding =
            std::exchange(mut_->check_register_binding,
                          CheckRegisterBinding{
                              .values_first = row_first,
                              .rowid_register = rowid,
                              .source_column_begin = virtual_target->check_source_column_begin,
                              .column_count = virtual_target->columns.size(),
                              .rowid_alias = virtual_target->rowid_alias,
                          });
        auto emitted = EmitExpression(*term_expr, output);
        mut_->check_register_binding = saved_binding;
        if (!emitted.has_value()) {
          return emitted;
        }
        continue;
      }
      const RegisterId src =
          terms[index].rowid ? rowid
                             : RegisterId{row_first.value() +
                                          static_cast<std::uint32_t>(terms[index].column.value)};
      if (auto copied = Append(CopyInstruction{.input = src, .output = output});
          !copied.has_value()) {
        return copied;
      }
    }
    if (is_without_rowid) {
      for (std::size_t index = 0; index < suffix_terms.size(); ++index) {
        const RegisterId output{kFirstKey.value() + key_count + static_cast<std::uint32_t>(index)};
        const RegisterId src{row_first.value() +
                             static_cast<std::uint32_t>(suffix_terms[index].column.value)};
        if (auto copied = Append(CopyInstruction{.input = src, .output = output});
            !copied.has_value()) {
          return copied;
        }
      }
    }
    if (auto inserted = Append(InsertSorterInstruction{
            .sorter = sorter,
            .first_value = kFirstKey,
            .value_count = total_fields,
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
    if (is_without_rowid) {
      for (std::size_t index = 0; index < suffix_terms.size(); ++index) {
        const RegisterId output{kFirstKey.value() + key_count + static_cast<std::uint32_t>(index)};
        if (auto field = Append(ReadFieldInstruction{
                .cursor = table_cursor,
                .field = CursorFieldId{key_count + static_cast<std::uint32_t>(index)},
                .output = output,
                .missing_value_affinity = suffix_terms[index].affinity,
            });
            !field.has_value()) {
          return field;
        }
      }
    }
    if (auto inserted = Append(InsertSorterInstruction{
            .sorter = sorter,
            .first_value = kFirstKey,
            .value_count = total_fields,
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
  if (!mut_->stat1_write_cursor.has_value() || table_name.empty()) {
    return std::unexpected(InternalFailure("sqlite_stat1 record metadata is incomplete"));
  }
  auto table = AddConstant(SqlValue::Text(Utf8View{table_name}));
  if (!table.has_value()) {
    return std::unexpected(std::move(table.error()));
  }
  LoweringResult<ConstantId> index = index_name.has_value()
                                         ? AddConstant(SqlValue::Text(Utf8View{*index_name}))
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
  const WriteCursorId cursor = AssumeValue(mut_->stat1_write_cursor);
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
  if (!mut_->stat1_write_cursor.has_value() ||
      mut_->analyze_index_cursors.size() != bound_analyze_->indexes().size() ||
      mut_->analyze_table_cursors.size() != bound_analyze_->tables().size()) {
    return std::unexpected(InternalFailure("ANALYZE lowering resources are incomplete"));
  }
  const WriteCursorId stat1_cursor = AssumeValue(mut_->stat1_write_cursor);
  if (analyze.creates_stat1) {
    if (!mut_->schema_write_cursor.has_value()) {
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
    auto name = AddConstant(SqlValue::Text(Utf8View{bound_analyze_->scope_name()}));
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
            .cursor = mut_->analyze_index_cursors[index],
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
            .cursor = mut_->analyze_table_cursors[table],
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

}  // namespace modern_sqlite::lowering_detail
