#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<BoundCreateTable> StatementBinder::RunCreateTable() {
  const auto& table = std::get<CreateTableStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(table.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, table.name.span, "invalid table name"));
  }
  std::uint16_t target_db_index = kMainDatabaseIndex;
  std::string target_schema_name{catalog_->schema_name()};
  if (table.temporary) {
    if (parts->size() == 2U && !IsTempSchemaName(parts->front())) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, table.name.span,
                                         "temporary table name must be unqualified"));
    }
    target_db_index = kTempDatabaseIndex;
    target_schema_name = "temp";
  } else if (parts->size() == 2U) {
    const auto resolved_db = catalog_->FindSchemaDatabaseIndex(parts->front());
    if (!resolved_db.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, table.name.span,
                                               "unknown database " + std::string{parts->front()}));
    }
    target_db_index = *resolved_db;
    const auto sname = catalog_->SchemaNameForDatabase(target_db_index);
    target_schema_name = sname.has_value() ? std::string{*sname} : std::string{parts->front()};
  }
  const std::string_view table_name = parts->back();
  if (HasSqlitePrefix(table_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::ObjectNameReserved, table.name.span,
                          "object name reserved for internal use: " + std::string{table_name}));
  }
  if (catalog_->FindIndex(table_name, target_db_index).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::TableAlreadyExists, table.name.span,
                          "there is already an index named " + std::string{table_name}));
  }

  auto output = std::make_unique<BoundCreateTable::Impl>();
  output->source.assign(tree_.source().bytes());
  output->catalog = catalog_;
  output->database_index = target_db_index;
  output->schema_name = target_schema_name;
  output->table_name = std::string{table_name};
  output->if_not_exists = table.if_not_exists;
  const bool conflict_view = (target_db_index == kMainDatabaseIndex &&
                              catalog_->FindView(table_name, SchemaScope::Main).has_value()) ||
                             (target_db_index == kTempDatabaseIndex &&
                              catalog_->FindView(table_name, SchemaScope::Temp).has_value());
  const bool conflict_vtab =
      target_db_index == kMainDatabaseIndex && catalog_->FindVirtualTable(table_name).has_value();
  if (catalog_->FindTable(table_name, target_db_index).has_value() || conflict_view ||
      conflict_vtab) {
    if (!table.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::TableAlreadyExists, table.name.span,
                            "table " + std::string{table_name} + " already exists"));
    }
    output->no_op = true;
    return BoundCreateTable(std::move(output));
  }

  output->without_rowid = table.without_rowid;

  const std::size_t retained_begin = table.name.parts.back().begin().value();
  const std::size_t retained_end = table.span.end().value();
  output->canonical_sql = "CREATE TABLE ";
  output->canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  output->columns.reserve(table.columns.size());

  std::vector<std::string> column_names;
  column_names.reserve(table.columns.size());
  std::vector<std::string> column_collations;
  column_collations.reserve(table.columns.size());
  std::vector<bool> column_not_null(table.columns.size(), false);
  std::vector<bool> column_is_generated(table.columns.size(), false);
  std::vector<std::optional<ExpressionId>> column_generated_expr(table.columns.size());
  std::size_t non_generated_count = 0;
  for (std::size_t index = 0; index < table.columns.size(); ++index) {
    const ColumnDefinition& column = table.columns[index];
    BindExpected<std::string> column_name = Dequote(column.name);
    if (!column_name.has_value()) {
      return std::unexpected(std::move(column_name.error()));
    }
    if (std::ranges::any_of(column_names, [&column_name](const std::string& existing) {
          return NamesEqual(existing, *column_name);
        })) {
      return std::unexpected(BinderError(BindErrorCode::DuplicateColumn, column.name,
                                         "duplicate column name: " + *column_name));
    }
    column_names.push_back(*column_name);

    std::optional<std::string> declared_type;
    if (column.type_name.has_value()) {
      BindExpected<std::string> decoded_type = Dequote(*column.type_name);
      if (!decoded_type.has_value()) {
        return std::unexpected(std::move(decoded_type.error()));
      }
      declared_type = std::move(*decoded_type);
    }
    TypeAffinity affinity = TypeAffinity::Blob;
    if (table.strict) {
      if (!declared_type.has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, column.name,
                        "missing datatype for " + std::string{table_name} + "." + *column_name));
      }
      if (NamesEqual(*declared_type, "INT") || NamesEqual(*declared_type, "INTEGER")) {
        affinity = TypeAffinity::Integer;
      } else if (NamesEqual(*declared_type, "REAL")) {
        affinity = TypeAffinity::Real;
      } else if (NamesEqual(*declared_type, "TEXT")) {
        affinity = TypeAffinity::Text;
      } else if (NamesEqual(*declared_type, "BLOB") || NamesEqual(*declared_type, "ANY")) {
        affinity = TypeAffinity::Blob;
      } else {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, *column.type_name,
                                           "unknown datatype for " + std::string{table_name} + "." +
                                               *column_name + ": \"" + *declared_type + "\""));
      }
    } else {
      affinity = DetermineTypeAffinity(declared_type.has_value()
                                           ? std::optional<std::string_view>{*declared_type}
                                           : std::nullopt);
    }
    bool not_null = false;
    std::string collation_name = "BINARY";
    std::optional<SourceSpan> default_expression;
    for (const ColumnConstraint& constraint : column.constraints) {
      if (std::holds_alternative<NullColumnConstraint>(constraint.payload)) {
        continue;
      }
      if (std::holds_alternative<NotNullColumnConstraint>(constraint.payload)) {
        not_null = true;
        continue;
      }
      if (const auto* collate = std::get_if<CollateColumnConstraint>(&constraint.payload);
          collate != nullptr) {
        BindExpected<std::string> decoded = Dequote(collate->collation);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        if (FindRegisteredCollation(*decoded) == nullptr) {
          return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, collate->collation,
                                             "no such collation sequence: " + *decoded));
        }
        collation_name = std::move(*decoded);
        continue;
      }
      if (const auto* default_constraint =
              std::get_if<DefaultColumnConstraint>(&constraint.payload);
          default_constraint != nullptr) {
        if (column_is_generated[index]) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "cannot use DEFAULT on a generated column"));
        }
        auto validated = ValidateCreateDefault(default_constraint->expression, *column_name);
        if (!validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        default_expression = tree_.expression(default_constraint->expression).span;
        continue;
      }
      if (const auto* generated = std::get_if<GeneratedColumnConstraint>(&constraint.payload);
          generated != nullptr) {
        if (column_is_generated[index] || default_expression.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "error in generated column \"" + *column_name + "\""));
        }
        column_is_generated[index] = true;
        column_generated_expr[index] = generated->expression;
        continue;
      }
      if (std::holds_alternative<PrimaryKeyColumnConstraint>(constraint.payload) ||
          std::holds_alternative<UniqueColumnConstraint>(constraint.payload) ||
          std::holds_alternative<CheckColumnConstraint>(constraint.payload) ||
          std::holds_alternative<ForeignKeyColumnConstraint>(constraint.payload) ||
          std::holds_alternative<DeferrableColumnConstraint>(constraint.payload)) {
        continue;
      }
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, constraint.span,
                                         "column constraint is not supported"));
    }
    if (!column_is_generated[index]) {
      ++non_generated_count;
    }

    column_collations.push_back(std::move(collation_name));
    column_not_null[index] = not_null;
    output->columns.push_back(BoundCreateColumn{
        .column = ColumnId{index},
        .name = std::move(*column_name),
        .declared_type = std::move(declared_type),
        .affinity = affinity,
        .not_null = not_null,
        .default_expression = default_expression,
        .rowid_alias = false,
    });
  }

  struct PendingAutoIndex {
    std::string name;
    bool is_primary_key = false;
    ConflictAction conflict = ConflictAction::Default;
    std::vector<BoundCreateIndexTerm> terms;
  };
  std::vector<PendingAutoIndex> pending_indexes;
  bool primary_seen = false;
  std::optional<ColumnId> rowid_alias;
  bool autoincrement = false;

  const auto add_auto_index = [&](bool is_pk, ConflictAction conflict,
                                  std::vector<BoundCreateIndexTerm> terms,
                                  SourceSpan span) -> BindExpected<void> {
    for (PendingAutoIndex& existing : pending_indexes) {
      if (existing.terms.size() != terms.size()) {
        continue;
      }
      bool same = true;
      for (std::size_t t = 0; t < terms.size(); ++t) {
        if (existing.terms[t].column != terms[t].column ||
            !NamesEqual(existing.terms[t].collation_name, terms[t].collation_name)) {
          same = false;
          break;
        }
      }
      if (!same) {
        continue;
      }
      if (existing.conflict == ConflictAction::Default) {
        existing.conflict = conflict;
      } else if (conflict != ConflictAction::Default && conflict != existing.conflict) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, span,
                        "conflicting ON CONFLICT clauses on equivalent constraints"));
      }
      if (is_pk) {
        existing.is_primary_key = true;
      }
      return {};
    }
    const std::size_t ordinal = pending_indexes.size() + 1U;
    pending_indexes.push_back(PendingAutoIndex{
        .name = "sqlite_autoindex_" + std::string{table_name} + "_" + std::to_string(ordinal),
        .is_primary_key = is_pk,
        .conflict = conflict,
        .terms = std::move(terms),
    });
    return {};
  };

  const auto resolve_constraint_term =
      [&](const IndexedTerm& term) -> BindExpected<BoundCreateIndexTerm> {
    ExpressionId expr_id = term.expression;
    std::optional<SourceSpan> collation_span = term.collation;
    while (true) {
      const Expression& expr = tree_.expression(expr_id);
      if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload);
          paren != nullptr) {
        expr_id = paren->inner;
        continue;
      }
      if (const auto* collate = std::get_if<CollateExpression>(&expr.payload); collate != nullptr) {
        if (!collation_span.has_value()) {
          collation_span = collate->collation;
        }
        expr_id = collate->operand;
        continue;
      }
      break;
    }
    const Expression& expr = tree_.expression(expr_id);
    std::optional<std::string> col_name;
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      BindExpected<DecodedNameParts> col_parts = NameParts(ident->name);
      if (!col_parts.has_value()) {
        return std::unexpected(std::move(col_parts.error()));
      }
      if (col_parts->size() != 1U) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, term.span,
                        "qualified column names are not allowed in constraints"));
      }
      col_name = std::string{col_parts->front()};
    } else if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload);
               lit != nullptr && lit->kind == LiteralKind::String) {
      BindExpected<std::string> decoded = Dequote(lit->token);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      col_name = std::move(*decoded);
    } else {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, term.span,
                                         "expressions prohibited in PRIMARY KEY and UNIQUE"));
    }
    std::optional<ColumnId> col_id;
    for (std::size_t idx = 0; idx < column_names.size(); ++idx) {
      if (NamesEqual(column_names[idx], *col_name)) {
        col_id = ColumnId{idx};
        break;
      }
    }
    if (!col_id.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::NoSuchColumn, term.span, "no such column: " + *col_name));
    }
    std::string collation = column_collations[col_id->value];
    if (collation_span.has_value()) {
      BindExpected<std::string> decoded = Dequote(*collation_span);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      if (FindRegisteredCollation(*decoded) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, *collation_span,
                                           "no such collation sequence: " + *decoded));
      }
      collation = std::move(*decoded);
    }
    return BoundCreateIndexTerm{
        .column = *col_id,
        .affinity = output->columns[col_id->value].affinity,
        .collation_name = std::move(collation),
        .order = term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
        .rowid = false,
    };
  };

  struct DeferredRowIdPrimary {
    std::vector<BoundCreateIndexTerm> terms;
    ConflictAction conflict = ConflictAction::Default;
    SourceSpan span{};
  };
  std::optional<DeferredRowIdPrimary> deferred_without_rowid_primary;

  const auto register_primary = [&](std::vector<BoundCreateIndexTerm> terms,
                                    ConflictAction conflict, bool has_autoinc,
                                    std::optional<ColumnId> possible_alias, bool declared_desc,
                                    SourceSpan span) -> BindExpected<void> {
    if (primary_seen) {
      return std::unexpected(
          BinderError(BindErrorCode::DuplicateColumn, span,
                      "table \"" + std::string{table_name} + "\" has more than one primary key"));
    }
    primary_seen = true;
    for (const BoundCreateIndexTerm& term : terms) {
      if (column_is_generated[term.column.value]) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                           "generated columns cannot be part of the PRIMARY KEY"));
      }
    }
    bool is_rowid_alias = false;
    if (possible_alias.has_value() && terms.size() == 1U && !declared_desc) {
      const BoundCreateColumn& col = output->columns[possible_alias->value];
      is_rowid_alias = col.declared_type.has_value() && NamesEqual(*col.declared_type, "INTEGER");
    }
    if (has_autoinc && table.without_rowid) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "AUTOINCREMENT not allowed on WITHOUT ROWID tables"));
    }
    if (has_autoinc && !is_rowid_alias) {
      return std::unexpected(
          BinderError(BindErrorCode::InvalidInput, span,
                      "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY"));
    }
    if (is_rowid_alias && !table.without_rowid) {
      rowid_alias = *possible_alias;
      autoincrement = has_autoinc;
      output->columns[possible_alias->value].rowid_alias = true;
      return {};
    }
    if (table.strict || table.without_rowid) {
      for (const BoundCreateIndexTerm& term : terms) {
        column_not_null[term.column.value] = true;
        output->columns[term.column.value].not_null = true;
      }
    }
    if (is_rowid_alias && table.without_rowid) {
      deferred_without_rowid_primary.emplace(DeferredRowIdPrimary{
          .terms = std::move(terms),
          .conflict = conflict,
          .span = span,
      });
      return {};
    }
    return add_auto_index(true, conflict, std::move(terms), span);
  };

  for (std::size_t col_idx = 0; col_idx < table.columns.size(); ++col_idx) {
    for (const ColumnConstraint& constraint : table.columns[col_idx].constraints) {
      if (const auto* key = std::get_if<PrimaryKeyColumnConstraint>(&constraint.payload);
          key != nullptr) {
        std::vector<BoundCreateIndexTerm> terms{BoundCreateIndexTerm{
            .column = ColumnId{col_idx},
            .affinity = output->columns[col_idx].affinity,
            .collation_name = column_collations[col_idx],
            .order =
                key->order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
            .rowid = false,
        }};
        if (auto ok = register_primary(std::move(terms), key->conflict, key->autoincrement,
                                       ColumnId{col_idx}, key->order == SortOrder::Descending,
                                       constraint.span);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      } else if (const auto* unique = std::get_if<UniqueColumnConstraint>(&constraint.payload);
                 unique != nullptr) {
        std::vector<BoundCreateIndexTerm> terms{BoundCreateIndexTerm{
            .column = ColumnId{col_idx},
            .affinity = output->columns[col_idx].affinity,
            .collation_name = column_collations[col_idx],
            .order = SortOrder::Ascending,
            .rowid = false,
        }};
        if (auto ok = add_auto_index(false, unique->conflict, std::move(terms), constraint.span);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      } else if (const auto* check = std::get_if<CheckColumnConstraint>(&constraint.payload);
                 check != nullptr) {
        if (auto ok = ValidateCreateCheckExpression(check->expression, column_names,
                                                    !table.without_rowid);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      } else if (const auto* fk = std::get_if<ForeignKeyColumnConstraint>(&constraint.payload);
                 fk != nullptr) {
        auto parent_table = Dequote(fk->clause.parent_table);
        if (!parent_table.has_value()) {
          return std::unexpected(std::move(parent_table.error()));
        }
        if (!fk->clause.parent_columns.empty() && fk->clause.parent_columns.size() != 1U) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "foreign key on " + column_names[col_idx] +
                                                 " should reference only one column of table " +
                                                 *parent_table));
        }
        for (const SourceSpan col_span : fk->clause.parent_columns) {
          auto pcol = Dequote(col_span);
          if (!pcol.has_value()) {
            return std::unexpected(std::move(pcol.error()));
          }
        }
      }
    }
  }

  for (const TableConstraint& constraint : table.constraints) {
    if (const auto* primary = std::get_if<PrimaryKeyTableConstraint>(&constraint.payload);
        primary != nullptr) {
      std::vector<BoundCreateIndexTerm> terms;
      terms.reserve(primary->terms.size());
      for (const IndexedTerm& term : primary->terms) {
        auto resolved = resolve_constraint_term(term);
        if (!resolved.has_value()) {
          return std::unexpected(std::move(resolved.error()));
        }
        terms.push_back(std::move(*resolved));
      }
      const std::optional<ColumnId> alias =
          terms.size() == 1U ? std::optional<ColumnId>{terms.front().column} : std::nullopt;
      if (auto ok = register_primary(std::move(terms), primary->conflict, primary->autoincrement,
                                     alias, false, constraint.span);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* unique = std::get_if<UniqueTableConstraint>(&constraint.payload);
               unique != nullptr) {
      std::vector<BoundCreateIndexTerm> terms;
      terms.reserve(unique->terms.size());
      for (const IndexedTerm& term : unique->terms) {
        auto resolved = resolve_constraint_term(term);
        if (!resolved.has_value()) {
          return std::unexpected(std::move(resolved.error()));
        }
        terms.push_back(std::move(*resolved));
      }
      if (auto ok = add_auto_index(false, unique->conflict, std::move(terms), constraint.span);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* check = std::get_if<CheckTableConstraint>(&constraint.payload);
               check != nullptr) {
      if (auto ok =
              ValidateCreateCheckExpression(check->expression, column_names, !table.without_rowid);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* fk = std::get_if<ForeignKeyTableConstraint>(&constraint.payload);
               fk != nullptr) {
      if (!fk->clause.parent_columns.empty() &&
          fk->clause.parent_columns.size() != fk->columns.size()) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, constraint.span,
                        "number of columns in foreign key does not match the number of columns in "
                        "the referenced table"));
      }
      auto parent_table = Dequote(fk->clause.parent_table);
      if (!parent_table.has_value()) {
        return std::unexpected(std::move(parent_table.error()));
      }
      for (const SourceSpan col_span : fk->columns) {
        auto col_name = Dequote(col_span);
        if (!col_name.has_value()) {
          return std::unexpected(std::move(col_name.error()));
        }
        bool found = false;
        for (const std::string& existing : column_names) {
          if (NamesEqual(existing, *col_name)) {
            found = true;
            break;
          }
        }
        if (!found) {
          return std::unexpected(
              BinderError(BindErrorCode::NoSuchColumn, col_span,
                          "unknown column \"" + *col_name + "\" in foreign key definition"));
        }
      }
      for (const SourceSpan col_span : fk->clause.parent_columns) {
        auto pcol = Dequote(col_span);
        if (!pcol.has_value()) {
          return std::unexpected(std::move(pcol.error()));
        }
      }
    }
  }

  if (non_generated_count == 0U) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, table.span,
                                       "must have at least one non-generated column"));
  }
  std::vector<std::vector<bool>> gen_deps(table.columns.size());
  for (std::size_t col_idx = 0; col_idx < table.columns.size(); ++col_idx) {
    if (column_generated_expr[col_idx].has_value()) {
      if (auto ok =
              ValidateCreateGeneratedExpression(*column_generated_expr[col_idx], column_names);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      gen_deps[col_idx].assign(table.columns.size(), false);
      std::vector<ExpressionId> stack{*column_generated_expr[col_idx]};
      while (!stack.empty()) {
        const ExpressionId eid = stack.back();
        stack.pop_back();
        const Expression& e = tree_.expression(eid);
        if (const auto* ident = std::get_if<IdentifierExpression>(&e.payload);
            ident != nullptr && ident->name.parts.size() == 1U) {
          if (auto cname = Dequote(ident->name.parts.front()); cname.has_value()) {
            for (std::size_t k = 0; k < column_names.size(); ++k) {
              if (NamesEqual(column_names[k], *cname)) {
                gen_deps[col_idx][k] = true;
                break;
              }
            }
          }
        } else if (const auto* lit = std::get_if<LiteralExpression>(&e.payload);
                   lit != nullptr && lit->kind == LiteralKind::String) {
          const std::string_view tok = SpanText(lit->token);
          if (!tok.empty() && tok.front() == '"') {
            if (auto cname = Dequote(lit->token); cname.has_value()) {
              for (std::size_t k = 0; k < column_names.size(); ++k) {
                if (NamesEqual(column_names[k], *cname)) {
                  gen_deps[col_idx][k] = true;
                  break;
                }
              }
            }
          }
        } else if (const auto* p = std::get_if<ParenthesizedExpression>(&e.payload); p != nullptr) {
          stack.push_back(p->inner);
        } else if (const auto* u = std::get_if<UnaryExpression>(&e.payload); u != nullptr) {
          stack.push_back(u->operand);
        } else if (const auto* b = std::get_if<BinaryExpression>(&e.payload); b != nullptr) {
          stack.push_back(b->left);
          stack.push_back(b->right);
          if (b->escape.has_value()) {
            stack.push_back(*b->escape);
          }
        } else if (const auto* c = std::get_if<CollateExpression>(&e.payload); c != nullptr) {
          stack.push_back(c->operand);
        } else if (const auto* ca = std::get_if<CastExpression>(&e.payload); ca != nullptr) {
          stack.push_back(ca->operand);
        } else if (const auto* nt = std::get_if<NullTestExpression>(&e.payload); nt != nullptr) {
          stack.push_back(nt->operand);
        } else if (const auto* bt = std::get_if<BetweenExpression>(&e.payload); bt != nullptr) {
          stack.push_back(bt->operand);
          stack.push_back(bt->low);
          stack.push_back(bt->high);
        } else if (const auto* in_e = std::get_if<InExpression>(&e.payload); in_e != nullptr) {
          stack.push_back(in_e->operand);
          for (const ExpressionId v : in_e->values) {
            stack.push_back(v);
          }
        } else if (const auto* ce = std::get_if<CaseExpression>(&e.payload); ce != nullptr) {
          if (ce->base.has_value()) {
            stack.push_back(*ce->base);
          }
          for (const CaseWhenClause& br : ce->branches) {
            stack.push_back(br.when);
            stack.push_back(br.then);
          }
          if (ce->else_expression.has_value()) {
            stack.push_back(*ce->else_expression);
          }
        } else if (const auto* fn = std::get_if<FunctionCallExpression>(&e.payload);
                   fn != nullptr) {
          for (const ExpressionId arg : fn->arguments) {
            stack.push_back(arg);
          }
        }
      }
    }
  }
  {
    std::vector<bool> available(table.columns.size(), true);
    std::size_t remaining = 0U;
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (column_is_generated[c]) {
        available[c] = false;
        ++remaining;
      }
    }
    while (remaining > 0U) {
      bool progressed = false;
      for (std::size_t c = 0; c < table.columns.size(); ++c) {
        if (available[c]) {
          continue;
        }
        bool ready = true;
        for (std::size_t d = 0; d < gen_deps[c].size(); ++d) {
          if (gen_deps[c][d] && !available[d]) {
            ready = false;
            break;
          }
        }
        if (ready) {
          available[c] = true;
          --remaining;
          progressed = true;
        }
      }
      if (!progressed) {
        for (std::size_t c = 0; c < table.columns.size(); ++c) {
          if (!available[c]) {
            return std::unexpected(
                BinderError(BindErrorCode::InvalidInput, table.columns[c].span,
                            "generated column loop on \"" + column_names[c] + "\""));
          }
        }
      }
    }
  }

  if (deferred_without_rowid_primary.has_value()) {
    if (auto ok = add_auto_index(true, deferred_without_rowid_primary->conflict,
                                 std::move(deferred_without_rowid_primary->terms),
                                 deferred_without_rowid_primary->span);
        !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
  }
  if (table.without_rowid && !primary_seen) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, table.span,
                                       "PRIMARY KEY missing on table " + std::string{table_name}));
  }

  output->auto_indexes.reserve(pending_indexes.size());
  for (PendingAutoIndex& pending : pending_indexes) {
    if (table.without_rowid && pending.is_primary_key) {
      std::vector<BoundCreateIndexTerm> normalized;
      normalized.reserve(pending.terms.size());
      for (BoundCreateIndexTerm& candidate : pending.terms) {
        const bool duplicate =
            std::ranges::any_of(normalized, [&](const BoundCreateIndexTerm& existing) {
              return existing.column == candidate.column &&
                     NamesEqual(existing.collation_name, candidate.collation_name);
            });
        if (!duplicate) {
          normalized.push_back(std::move(candidate));
        }
      }
      pending.terms = std::move(normalized);
    }
    bool all_not_null = true;
    for (BoundCreateIndexTerm& term : pending.terms) {
      term.rowid = rowid_alias.has_value() && term.column == *rowid_alias;
      if (!term.rowid && !column_not_null[term.column.value]) {
        all_not_null = false;
      }
    }
    output->auto_indexes.push_back(BoundCreateAutoIndex{
        .name = std::move(pending.name),
        .is_primary_key = pending.is_primary_key,
        .unique_not_null = all_not_null,
        .terms = std::move(pending.terms),
    });
  }
  output->rowid_alias = rowid_alias;
  output->autoincrement = autoincrement;
  output->creates_sqlite_sequence =
      autoincrement && !catalog_->FindTable("sqlite_sequence", target_db_index).has_value();
  return BoundCreateTable(std::move(output));
}

BindExpected<BoundCreateIndex> StatementBinder::RunCreateIndex() {
  const auto& index = std::get<CreateIndexStatement>(tree_.statement());
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return std::unexpected(std::move(environment.error()));
  }

  BindExpected<DecodedNameParts> index_parts = NameParts(index.name);
  if (!index_parts.has_value()) {
    return std::unexpected(std::move(index_parts.error()));
  }
  if (index_parts->empty() || index_parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, index.name.span, "invalid index name"));
  }
  std::optional<std::uint16_t> explicit_db;
  if (index_parts->size() == 2U) {
    explicit_db = catalog_->FindSchemaDatabaseIndex(index_parts->front());
    if (!explicit_db.has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchTable, index.name.span,
                            "unknown database " + std::string{index_parts->front()}));
    }
  }
  BindExpected<DecodedNameParts> table_parts = NameParts(index.table);
  if (!table_parts.has_value()) {
    return std::unexpected(std::move(table_parts.error()));
  }
  if (table_parts->size() != 1U) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, index.table.span,
                                       "CREATE INDEX table names must be unqualified"));
  }

  const std::string_view index_name = index_parts->back();
  const std::string_view table_name = table_parts->back();
  const std::optional<TableId> table_id = explicit_db.has_value()
                                              ? catalog_->FindTable(table_name, *explicit_db)
                                              : catalog_->FindTable(table_name);
  if (!table_id.has_value()) {
    const std::string prefix =
        explicit_db.has_value() ? (std::string{index_parts->front()} + ".") : std::string{"main."};
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, index.table.span,
                                             "no such table: " + prefix + std::string{table_name}));
  }
  const CatalogTable& table = catalog_->table(*table_id);
  const std::uint16_t target_db_index = table.database_index;
  if (HasSqlitePrefix(table.name)) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, index.table.span,
                                       "table shape is not supported for CREATE INDEX"));
  }
  if (HasSqlitePrefix(index_name)) {
    return std::unexpected(
        BinderError(BindErrorCode::ObjectNameReserved, index.name.span,
                    "object name reserved for internal use: " + std::string{index_name}));
  }
  const bool conflict_view = (target_db_index == kMainDatabaseIndex &&
                              catalog_->FindView(index_name, SchemaScope::Main).has_value()) ||
                             (target_db_index == kTempDatabaseIndex &&
                              catalog_->FindView(index_name, SchemaScope::Temp).has_value());
  const bool conflict_vtab =
      target_db_index == kMainDatabaseIndex && catalog_->FindVirtualTable(index_name).has_value();
  if (catalog_->FindTable(index_name, target_db_index).has_value() || conflict_view ||
      conflict_vtab) {
    return std::unexpected(
        BinderError(BindErrorCode::TableAlreadyExists, index.name.span,
                    "there is already a table or view named " + std::string{index_name}));
  }

  auto output = std::make_unique<BoundCreateIndex::Impl>();
  output->source.assign(tree_.source().bytes());
  output->catalog = catalog_;
  output->database_index = target_db_index;
  output->schema_name = table.schema_name;
  output->table = *table_id;
  output->table_root_page = table.root_page;
  output->index_name = std::string{index_name};
  output->table_name = table.name;
  output->unique = index.unique;
  output->unique_not_null = index.unique;
  output->if_not_exists = index.if_not_exists;
  output->without_rowid = table.without_rowid;

  if (catalog_->FindIndex(index_name, target_db_index).has_value()) {
    if (!index.if_not_exists) {
      return std::unexpected(BinderError(BindErrorCode::IndexAlreadyExists, index.name.span,
                                         "index " + std::string{index_name} + " already exists"));
    }
    output->no_op = true;
    return BoundCreateIndex(std::move(output));
  }

  std::vector<std::string> column_names;
  const auto ensure_column_names = [&]() -> std::span<const std::string> {
    if (column_names.empty() && !table.columns.empty()) {
      column_names.reserve(table.columns.size());
      for (const CatalogColumn& col : table.columns) {
        column_names.push_back(col.name);
      }
    }
    return column_names;
  };
  if (index.where.has_value()) {
    if (auto valid_where = ValidateCreatePartialIndexWhere(
            *index.where, table.name, ensure_column_names(), !table.without_rowid);
        !valid_where.has_value()) {
      return std::unexpected(std::move(valid_where.error()));
    }
  }

  output->terms.reserve(index.terms.size());
  std::vector<std::uint8_t> expression_terms;
  bool has_expression_term = false;
  for (std::size_t term_idx = 0U; term_idx < index.terms.size(); ++term_idx) {
    const IndexedTerm& term = index.terms[term_idx];
    ExpressionId expression_id = term.expression;
    std::optional<SourceSpan> collation_span = term.collation;
    while (true) {
      const Expression& expression = tree_.expression(expression_id);
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
          parenthesized != nullptr) {
        expression_id = parenthesized->inner;
        continue;
      }
      if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
          collate != nullptr) {
        if (!collation_span.has_value()) {
          collation_span = collate->collation;
        }
        expression_id = collate->operand;
        continue;
      }
      break;
    }

    const Expression& expression = tree_.expression(expression_id);
    std::optional<ColumnId> column_id;
    if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
        identifier != nullptr) {
      BindExpected<DecodedNameParts> column_parts = NameParts(identifier->name);
      if (!column_parts.has_value()) {
        return std::unexpected(std::move(column_parts.error()));
      }
      if (column_parts->size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, term.span,
                                           "the \".\" operator prohibited in index expressions"));
      }
      column_id = catalog_->FindColumn(*table_id, column_parts->front());
      if (!column_id.has_value()) {
        const std::string_view raw_tok = SpanText(identifier->name.parts.front());
        const bool bool_lit = internal::DefaultBooleanValue(tree_, *identifier).has_value();
        const bool dqs_lit =
            options_.enable_double_quoted_strings && !raw_tok.empty() && raw_tok.front() == '"';
        if (!bool_lit && !dqs_lit) {
          return std::unexpected(
              SchemaLookupError(BindErrorCode::NoSuchColumn, term.span,
                                "no such column: " + std::string{column_parts->front()}));
        }
      }
    } else if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
               literal != nullptr && literal->kind == LiteralKind::String) {
      BindExpected<std::string> decoded = Dequote(literal->token);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      column_id = catalog_->FindColumn(*table_id, *decoded);
      if (!column_id.has_value()) {
        return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchColumn, term.span,
                                                 "no such column: " + *decoded));
      }
    }

    if (column_id.has_value()) {
      const CatalogColumn& column = table.columns[column_id->value];
      std::string collation_name = column.collation_name;
      if (collation_span.has_value()) {
        BindExpected<std::string> decoded = Dequote(*collation_span);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        collation_name = std::move(*decoded);
      }
      if (FindRegisteredCollation(collation_name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, term.span,
                                           "no such collation sequence: " + collation_name));
      }
      const bool rowid = table.rowid_alias == *column_id;
      const bool not_null = rowid || column.effective_not_null_conflict.has_value();
      output->unique_not_null = output->unique_not_null && not_null;
      output->terms.push_back(BoundCreateIndexTerm{
          .column = *column_id,
          .affinity = column.affinity,
          .collation_name = std::move(collation_name),
          .order =
              term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
          .rowid = rowid,
      });
    } else {
      if (auto valid_expr = ValidateCreateIndexExpression(term.expression, ensure_column_names());
          !valid_expr.has_value()) {
        return std::unexpected(std::move(valid_expr.error()));
      }
      std::string collation_name{"BINARY"};
      if (collation_span.has_value()) {
        BindExpected<std::string> decoded = Dequote(*collation_span);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        collation_name = std::move(*decoded);
      }
      if (FindRegisteredCollation(collation_name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, term.span,
                                           "no such collation sequence: " + collation_name));
      }
      output->unique_not_null = false;
      if (expression_terms.empty()) {
        expression_terms.assign(index.terms.size(), 0U);
      }
      expression_terms[term_idx] = 1U;
      has_expression_term = true;
      output->terms.push_back(BoundCreateIndexTerm{
          .column = ColumnId{},
          .affinity = TypeAffinity::None,
          .collation_name = std::move(collation_name),
          .order =
              term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
          .rowid = false,
      });
    }
  }

  if (table.without_rowid) {
    const std::optional<IndexId> primary_id = catalog_->primary_key_index(*table_id);
    if (!primary_id.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, index.table.span,
                                         "WITHOUT ROWID table is missing its primary key index"));
    }
    const CatalogIndex& primary = catalog_->index(*primary_id);
    for (std::size_t t = 0U; t < primary.key_term_count; ++t) {
      const CatalogIndexTerm& pk_term = primary.terms[t];
      const auto* pk_col = std::get_if<ColumnId>(&pk_term.target);
      if (pk_col == nullptr || pk_col->value >= table.columns.size()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, index.table.span,
                                           "WITHOUT ROWID primary key term is invalid"));
      }
      if (FindRegisteredCollation(pk_term.collation_name) == nullptr) {
        return std::unexpected(
            BinderError(BindErrorCode::NoSuchCollation, index.table.span,
                        "no such collation sequence: " + pk_term.collation_name));
      }
      bool already_key = false;
      for (std::size_t idx = 0U; idx < output->terms.size(); ++idx) {
        const bool is_expr = idx < expression_terms.size() && expression_terms[idx] != 0U;
        if (!is_expr && output->terms[idx].column == *pk_col &&
            NamesEqual(output->terms[idx].collation_name, pk_term.collation_name)) {
          already_key = true;
          break;
        }
      }
      if (!already_key) {
        output->suffix_terms.push_back(BoundCreateIndexTerm{
            .column = *pk_col,
            .affinity = table.columns[pk_col->value].affinity,
            .collation_name = pk_term.collation_name,
            .order = pk_term.order,
            .rowid = false,
        });
      }
    }
  }

  bool indexes_virtual = false;
  for (std::size_t idx = 0U; idx < output->terms.size(); ++idx) {
    const bool is_expr = idx < expression_terms.size() && expression_terms[idx] != 0U;
    if (!is_expr && output->terms[idx].column.value < table.columns.size() &&
        table.columns[output->terms[idx].column.value].is_virtual()) {
      indexes_virtual = true;
      break;
    }
  }
  if (indexes_virtual || has_expression_term || index.where.has_value()) {
    if (auto bound = BindCreateIndexTargetAndPartial(index, *table_id, expression_terms, *output);
        !bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
  }

  const std::size_t retained_begin = index.name.parts.back().begin().value();
  const std::size_t retained_end = index.span.end().value();
  output->canonical_sql = index.unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ";
  output->canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  return BoundCreateIndex(std::move(output));
}

BindExpected<void> StatementBinder::ValidateCreateIndexExpression(
    ExpressionId root, std::span<const std::string> column_names) const {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId id = pending.back();
    pending.pop_back();
    const Expression& expr = tree_.expression(id);
    const SourceSpan span = expr.span;
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      pending.push_back(paren->inner);
      continue;
    }
    if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload); lit != nullptr) {
      if (lit->kind == LiteralKind::CurrentDate || lit->kind == LiteralKind::CurrentTime ||
          lit->kind == LiteralKind::CurrentTimestamp) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, span,
                        "non-deterministic functions prohibited in index expressions"));
      }
      if (auto valid_lit = ValidateLiteralToken(*lit, false); !valid_lit.has_value()) {
        return std::unexpected(std::move(valid_lit.error()));
      }
      continue;
    }
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "parameters prohibited in index expressions"));
    }
    if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "subqueries prohibited in index expressions"));
    }
    if (std::holds_alternative<RaiseExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "RAISE() may only be used within a trigger-program"));
    }
    if (std::holds_alternative<WildcardExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "wildcard prohibited in index expressions"));
    }
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      if (ident->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                           "the \".\" operator prohibited in index expressions"));
      }
      const SourceSpan col_span = ident->name.parts.front();
      auto col_name = Dequote(col_span);
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      const bool exists = std::ranges::any_of(
          column_names, [&](const std::string& col) { return NamesEqual(col, *col_name); });
      const std::string_view raw_tok = SpanText(col_span);
      const bool dqs_literal =
          options_.enable_double_quoted_strings && !raw_tok.empty() && raw_tok.front() == '"';
      const bool bool_lit = internal::DefaultBooleanValue(tree_, *ident).has_value();
      if (!exists && !dqs_literal && !bool_lit) {
        return std::unexpected(
            BinderError(BindErrorCode::NoSuchColumn, span, "no such column: " + *col_name));
      }
      continue;
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      pending.push_back(unary->operand);
    } else if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload);
               binary != nullptr) {
      if (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp ||
          binary->op == BinaryOperator::Match || binary->op == BinaryOperator::NotMatch) {
        const std::string_view fn_name =
            (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp)
                ? "regexp"
                : "match";
        return std::unexpected(NoSuchFunctionError(span, fn_name));
      }
      if (binary->op == BinaryOperator::Like || binary->op == BinaryOperator::NotLike ||
          binary->op == BinaryOperator::Glob || binary->op == BinaryOperator::NotGlob ||
          binary->op == BinaryOperator::JsonExtract ||
          binary->op == BinaryOperator::JsonExtractText) {
        const bool is_like =
            binary->op == BinaryOperator::Like || binary->op == BinaryOperator::NotLike;
        const std::string_view fn_name =
            is_like ? "like"
                    : ((binary->op == BinaryOperator::Glob || binary->op == BinaryOperator::NotGlob)
                           ? "glob"
                           : (binary->op == BinaryOperator::JsonExtractText ? "->>" : "->"));
        const std::size_t arity = (is_like && binary->escape.has_value()) ? 3U : 2U;
        const auto resolved = environment_.functions().Resolve(fn_name, arity);
        if (!resolved.has_value()) {
          return std::unexpected(NoSuchFunctionError(span, fn_name));
        }
        if (!(**resolved).is_deterministic()) {
          return std::unexpected(
              BinderError(BindErrorCode::InvalidInput, span,
                          "non-deterministic functions prohibited in index expressions"));
        }
      }
      pending.push_back(binary->left);
      pending.push_back(binary->right);
      if (binary->escape.has_value()) {
        pending.push_back(*binary->escape);
      }
    } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
               collate != nullptr) {
      auto name = Dequote(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      if (FindRegisteredCollation(*name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, collate->collation,
                                           "no such collation sequence: " + *name));
      }
      pending.push_back(collate->operand);
    } else if (std::holds_alternative<CastExpression>(expr.payload) ||
               std::holds_alternative<NullTestExpression>(expr.payload) ||
               std::holds_alternative<BetweenExpression>(expr.payload) ||
               std::holds_alternative<CaseExpression>(expr.payload) ||
               std::holds_alternative<InExpression>(expr.payload)) {
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { pending.push_back(child); });
    } else if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (fn->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                           "invalid function call in index expression"));
      }
      auto fn_name = Dequote(fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      if (fn->over.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                           "misuse of window function " + *fn_name + "()"));
      }
      if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                           "misuse of aggregate function " + *fn_name + "()"));
      }
      const bool is_special = NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull") ||
                              NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if") ||
                              NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely") ||
                              NamesEqual(*fn_name, "likelihood");
      if (is_special) {
        const std::size_t argc = fn->arguments.size();
        if (NamesEqual(*fn_name, "coalesce") && argc < 2U) {
          return std::unexpected(BinderError(BindErrorCode::WrongFunctionArity, span,
                                             "wrong number of arguments to function coalesce()"));
        }
        if (NamesEqual(*fn_name, "ifnull") && argc != 2U) {
          return std::unexpected(BinderError(BindErrorCode::WrongFunctionArity, span,
                                             "wrong number of arguments to function ifnull()"));
        }
        if ((NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if")) && argc < 2U) {
          return std::unexpected(
              BinderError(BindErrorCode::WrongFunctionArity, span,
                          "wrong number of arguments to function " + *fn_name + "()"));
        }
        if ((NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely")) && argc != 1U) {
          return std::unexpected(
              BinderError(BindErrorCode::WrongFunctionArity, span,
                          "wrong number of arguments to function " + *fn_name + "()"));
        }
        if (NamesEqual(*fn_name, "likelihood")) {
          if (argc != 2U) {
            return std::unexpected(
                BinderError(BindErrorCode::WrongFunctionArity, span,
                            "wrong number of arguments to function likelihood()"));
          }
          const Expression& prob_expr = UnparenthesizedExpression(tree_, fn->arguments[1]);
          const auto* prob_lit = std::get_if<LiteralExpression>(&prob_expr.payload);
          if (prob_lit == nullptr || prob_lit->kind != LiteralKind::Real) {
            return std::unexpected(BinderError(
                BindErrorCode::InvalidLiteral, span,
                "second argument to likelihood() must be a constant between 0.0 and 1.0"));
          }
          const std::string_view token = SpanText(prob_lit->token);
          const double parsed = internal::ParseSqliteReal(StripNumericUnderscores(token));
          if (parsed < 0.0 || parsed > 1.0) {
            return std::unexpected(BinderError(
                BindErrorCode::InvalidLiteral, span,
                "second argument to likelihood() must be a constant between 0.0 and 1.0"));
          }
        }
      } else {
        const bool is_agg = AggregateFunctionNameExists(*fn_name);
        const bool is_scalar = FunctionNameExists(*fn_name);
        if (is_agg && !is_scalar) {
          return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                             "misuse of aggregate function " + *fn_name + "()"));
        }
        if (!is_scalar) {
          return std::unexpected(NoSuchFunctionError(span, *fn_name));
        }
        const auto resolved = environment_.functions().Resolve(*fn_name, fn->arguments.size());
        if (!resolved.has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::WrongFunctionArity, span,
                          "wrong number of arguments to function " + *fn_name + "()"));
        }
        if (!(**resolved).is_deterministic()) {
          return std::unexpected(
              BinderError(BindErrorCode::InvalidInput, span,
                          "non-deterministic functions prohibited in index expressions"));
        }
      }
      for (const ExpressionId arg : fn->arguments) {
        pending.push_back(arg);
      }
    }
  }
  return {};
}

}  // namespace modern_sqlite::binder_detail
