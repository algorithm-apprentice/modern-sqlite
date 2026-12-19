#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

class StatementBinder::CreateTableBuilder final {
 public:
  CreateTableBuilder(StatementBinder& binder, const CreateTableStatement& table,
                     std::string_view table_name, std::uint16_t target_db_index,
                     BoundCreateTable::Impl& output)
      : binder_(binder),
        table_(table),
        table_name_(table_name),
        target_db_index_(target_db_index),
        output_(output),
        column_not_null_(table.columns.size(), false),
        column_is_generated_(table.columns.size(), false),
        column_generated_expr_(table.columns.size()) {}

  CreateTableBuilder(const CreateTableBuilder&) = delete;
  CreateTableBuilder& operator=(const CreateTableBuilder&) = delete;
  CreateTableBuilder(CreateTableBuilder&&) = delete;
  CreateTableBuilder& operator=(CreateTableBuilder&&) = delete;

  [[nodiscard]] BindExpected<void> Build() {
    if (auto ok = BindColumns(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = BindColumnConstraints(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = BindTableConstraints(); !ok.has_value()) {
      return ok;
    }
    if (auto ok = ValidateGeneratedColumnsAndCycles(); !ok.has_value()) {
      return ok;
    }
    return FinalizeAutoIndexes();
  }

 private:
  struct PendingAutoIndex {
    std::string name;
    bool is_primary_key = false;
    ConflictAction conflict = ConflictAction::Default;
    std::vector<BoundCreateIndexTerm> terms;
  };

  struct DeferredRowIdPrimary {
    std::vector<BoundCreateIndexTerm> terms;
    ConflictAction conflict = ConflictAction::Default;
    SourceSpan span{};
  };

  struct PrimaryKeySpec {
    std::vector<BoundCreateIndexTerm> terms;
    ConflictAction conflict = ConflictAction::Default;
    bool has_autoinc = false;
    std::optional<ColumnId> possible_alias{};
    bool declared_desc = false;
    SourceSpan span{};
  };

  [[nodiscard]] std::optional<ColumnId> FindColumn(std::string_view name) const noexcept {
    for (std::size_t idx = 0; idx < column_names_.size(); ++idx) {
      if (NamesEqual(column_names_[idx], name)) {
        return ColumnId{idx};
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] BindExpected<void> BindColumns() {
    output_.columns.reserve(table_.columns.size());
    column_names_.reserve(table_.columns.size());
    column_collations_.reserve(table_.columns.size());
    for (std::size_t index = 0; index < table_.columns.size(); ++index) {
      const ColumnDefinition& column = table_.columns[index];
      BindExpected<std::string> column_name = binder_.Dequote(column.name);
      if (!column_name.has_value()) {
        return std::unexpected(column_name.error());
      }
      if (FindColumn(*column_name).has_value()) {
        return std::unexpected(binder_.BinderError(BindErrorCode::DuplicateColumn, column.name,
                                                   "duplicate column name: " + *column_name));
      }
      column_names_.push_back(*column_name);

      std::optional<std::string> declared_type;
      if (column.type_name.has_value()) {
        BindExpected<std::string> decoded_type = binder_.Dequote(*column.type_name);
        if (!decoded_type.has_value()) {
          return std::unexpected(decoded_type.error());
        }
        declared_type = std::move(*decoded_type);
      }
      TypeAffinity affinity = TypeAffinity::Blob;
      if (table_.strict) {
        if (!declared_type.has_value()) {
          return std::unexpected(binder_.BinderError(
              BindErrorCode::InvalidInput, column.name,
              "missing datatype for " + std::string{table_name_} + "." + *column_name));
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
          return std::unexpected(binder_.BinderError(
              BindErrorCode::InvalidInput, column.type_name.value_or(column.name),
              "unknown datatype for " + std::string{table_name_} + "." + *column_name + ": \"" +
                  *declared_type + "\""));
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
          BindExpected<std::string> decoded = binder_.Dequote(collate->collation);
          if (!decoded.has_value()) {
            return std::unexpected(decoded.error());
          }
          if (binder_.FindRegisteredCollation(*decoded) == nullptr) {
            return std::unexpected(binder_.BinderError(BindErrorCode::NoSuchCollation,
                                                       collate->collation,
                                                       "no such collation sequence: " + *decoded));
          }
          collation_name = std::move(*decoded);
          continue;
        }
        if (const auto* default_constraint =
                std::get_if<DefaultColumnConstraint>(&constraint.payload);
            default_constraint != nullptr) {
          if (column_is_generated_[index]) {
            return std::unexpected(binder_.BinderError(BindErrorCode::InvalidInput, constraint.span,
                                                       "cannot use DEFAULT on a generated column"));
          }
          auto validated =
              binder_.ValidateCreateDefault(default_constraint->expression, *column_name);
          if (!validated.has_value()) {
            return std::unexpected(validated.error());
          }
          default_expression = binder_.tree_.expression(default_constraint->expression).span;
          continue;
        }
        if (const auto* generated = std::get_if<GeneratedColumnConstraint>(&constraint.payload);
            generated != nullptr) {
          if (column_is_generated_[index] || default_expression.has_value()) {
            return std::unexpected(
                binder_.BinderError(BindErrorCode::InvalidInput, constraint.span,
                                    "error in generated column \"" + *column_name + "\""));
          }
          column_is_generated_[index] = true;
          column_generated_expr_[index] = generated->expression;
          continue;
        }
        if (std::holds_alternative<PrimaryKeyColumnConstraint>(constraint.payload) ||
            std::holds_alternative<UniqueColumnConstraint>(constraint.payload) ||
            std::holds_alternative<CheckColumnConstraint>(constraint.payload) ||
            std::holds_alternative<ForeignKeyColumnConstraint>(constraint.payload) ||
            std::holds_alternative<DeferrableColumnConstraint>(constraint.payload)) {
          continue;
        }
        return std::unexpected(binder_.BinderError(BindErrorCode::UnsupportedFeature,
                                                   constraint.span,
                                                   "column constraint is not supported"));
      }
      if (!column_is_generated_[index]) {
        ++non_generated_count_;
      }

      column_collations_.push_back(std::move(collation_name));
      column_not_null_[index] = not_null;
      output_.columns.push_back(BoundCreateColumn{
          .column = ColumnId{index},
          .name = std::move(*column_name),
          .declared_type = std::move(declared_type),
          .affinity = affinity,
          .not_null = not_null,
          .default_expression = default_expression,
          .rowid_alias = false,
      });
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> AddAutoIndex(bool is_pk, ConflictAction conflict,
                                                std::vector<BoundCreateIndexTerm> terms,
                                                SourceSpan span) {
    for (PendingAutoIndex& existing : pending_indexes_) {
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
            binder_.BinderError(BindErrorCode::InvalidInput, span,
                                "conflicting ON CONFLICT clauses on equivalent constraints"));
      }
      if (is_pk) {
        existing.is_primary_key = true;
      }
      return {};
    }
    const std::size_t ordinal = pending_indexes_.size() + 1U;
    pending_indexes_.push_back(PendingAutoIndex{
        .name = "sqlite_autoindex_" + std::string{table_name_} + "_" + std::to_string(ordinal),
        .is_primary_key = is_pk,
        .conflict = conflict,
        .terms = std::move(terms),
    });
    return {};
  }

  [[nodiscard]] BindExpected<BoundCreateIndexTerm> ResolveConstraintTerm(
      const IndexedTerm& term) const {
    ExpressionId expr_id = term.expression;
    std::optional<SourceSpan> collation_span = term.collation;
    while (true) {
      const Expression& expr = binder_.tree_.expression(expr_id);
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
    const Expression& expr = binder_.tree_.expression(expr_id);
    std::string col_name;
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      BindExpected<DecodedNameParts> col_parts = binder_.NameParts(ident->name);
      if (!col_parts.has_value()) {
        return std::unexpected(col_parts.error());
      }
      if (col_parts->size() != 1U) {
        return std::unexpected(
            binder_.BinderError(BindErrorCode::InvalidInput, term.span,
                                "qualified column names are not allowed in constraints"));
      }
      col_name = std::string{col_parts->front()};
    } else if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload);
               lit != nullptr && lit->kind == LiteralKind::String) {
      BindExpected<std::string> decoded = binder_.Dequote(lit->token);
      if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
      }
      col_name = std::move(*decoded);
    } else {
      return std::unexpected(
          binder_.BinderError(BindErrorCode::InvalidInput, term.span,
                              "expressions prohibited in PRIMARY KEY and UNIQUE"));
    }
    const std::optional<ColumnId> col_id = FindColumn(col_name);
    if (!col_id.has_value()) {
      return std::unexpected(binder_.BinderError(BindErrorCode::NoSuchColumn, term.span,
                                                 "no such column: " + col_name));
    }
    std::string collation = column_collations_[col_id->value];
    if (collation_span.has_value()) {
      BindExpected<std::string> decoded = binder_.Dequote(*collation_span);
      if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
      }
      if (binder_.FindRegisteredCollation(*decoded) == nullptr) {
        return std::unexpected(binder_.BinderError(BindErrorCode::NoSuchCollation, *collation_span,
                                                   "no such collation sequence: " + *decoded));
      }
      collation = std::move(*decoded);
    }
    return BoundCreateIndexTerm{
        .column = *col_id,
        .affinity = output_.columns[col_id->value].affinity,
        .collation_name = std::move(collation),
        .order = term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
        .rowid = false,
    };
  }

  [[nodiscard]] BindExpected<std::vector<BoundCreateIndexTerm>> ResolveConstraintTerms(
      std::span<const IndexedTerm> source_terms) const {
    std::vector<BoundCreateIndexTerm> terms;
    terms.reserve(source_terms.size());
    for (const IndexedTerm& term : source_terms) {
      auto resolved = ResolveConstraintTerm(term);
      if (!resolved.has_value()) {
        return std::unexpected(resolved.error());
      }
      terms.push_back(std::move(*resolved));
    }
    return terms;
  }

  [[nodiscard]] BindExpected<void> RegisterPrimaryKey(PrimaryKeySpec spec) {
    if (primary_seen_) {
      return std::unexpected(binder_.BinderError(
          BindErrorCode::DuplicateColumn, spec.span,
          "table \"" + std::string{table_name_} + "\" has more than one primary key"));
    }
    primary_seen_ = true;
    for (const BoundCreateIndexTerm& term : spec.terms) {
      if (column_is_generated_[term.column.value]) {
        return std::unexpected(
            binder_.BinderError(BindErrorCode::InvalidInput, spec.span,
                                "generated columns cannot be part of the PRIMARY KEY"));
      }
    }
    bool is_rowid_alias = false;
    if (spec.possible_alias.has_value() && spec.terms.size() == 1U && !spec.declared_desc) {
      const BoundCreateColumn& col = output_.columns[spec.possible_alias->value];
      is_rowid_alias = col.declared_type.has_value() && NamesEqual(*col.declared_type, "INTEGER");
    }
    if (spec.has_autoinc && table_.without_rowid) {
      return std::unexpected(
          binder_.BinderError(BindErrorCode::InvalidInput, spec.span,
                              "AUTOINCREMENT not allowed on WITHOUT ROWID tables"));
    }
    if (spec.has_autoinc && !is_rowid_alias) {
      return std::unexpected(
          binder_.BinderError(BindErrorCode::InvalidInput, spec.span,
                              "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY"));
    }
    if (is_rowid_alias && !table_.without_rowid) {
      rowid_alias_ = *spec.possible_alias;
      autoincrement_ = spec.has_autoinc;
      output_.columns[spec.possible_alias->value].rowid_alias = true;
      return {};
    }
    if (table_.strict || table_.without_rowid) {
      for (const BoundCreateIndexTerm& term : spec.terms) {
        column_not_null_[term.column.value] = true;
        output_.columns[term.column.value].not_null = true;
      }
    }
    if (is_rowid_alias && table_.without_rowid) {
      deferred_without_rowid_primary_.emplace(DeferredRowIdPrimary{
          .terms = std::move(spec.terms),
          .conflict = spec.conflict,
          .span = spec.span,
      });
      return {};
    }
    return AddAutoIndex(true, spec.conflict, std::move(spec.terms), spec.span);
  }

  [[nodiscard]] BindExpected<void> BindColumnConstraints() {
    for (std::size_t col_idx = 0; col_idx < table_.columns.size(); ++col_idx) {
      for (const ColumnConstraint& constraint : table_.columns[col_idx].constraints) {
        if (const auto* key = std::get_if<PrimaryKeyColumnConstraint>(&constraint.payload);
            key != nullptr) {
          std::vector<BoundCreateIndexTerm> terms{BoundCreateIndexTerm{
              .column = ColumnId{col_idx},
              .affinity = output_.columns[col_idx].affinity,
              .collation_name = column_collations_[col_idx],
              .order = key->order == SortOrder::Descending ? SortOrder::Descending
                                                           : SortOrder::Ascending,
              .rowid = false,
          }};
          if (auto ok = RegisterPrimaryKey(PrimaryKeySpec{
                  .terms = std::move(terms),
                  .conflict = key->conflict,
                  .has_autoinc = key->autoincrement,
                  .possible_alias = ColumnId{col_idx},
                  .declared_desc = key->order == SortOrder::Descending,
                  .span = constraint.span,
              });
              !ok.has_value()) {
            return ok;
          }
        } else if (const auto* unique = std::get_if<UniqueColumnConstraint>(&constraint.payload);
                   unique != nullptr) {
          std::vector<BoundCreateIndexTerm> terms{BoundCreateIndexTerm{
              .column = ColumnId{col_idx},
              .affinity = output_.columns[col_idx].affinity,
              .collation_name = column_collations_[col_idx],
              .order = SortOrder::Ascending,
              .rowid = false,
          }};
          if (auto ok = AddAutoIndex(false, unique->conflict, std::move(terms), constraint.span);
              !ok.has_value()) {
            return ok;
          }
        } else if (const auto* check = std::get_if<CheckColumnConstraint>(&constraint.payload);
                   check != nullptr) {
          if (auto ok = binder_.ValidateCreateCheckExpression(check->expression, column_names_,
                                                              !table_.without_rowid);
              !ok.has_value()) {
            return ok;
          }
        } else if (const auto* fk = std::get_if<ForeignKeyColumnConstraint>(&constraint.payload);
                   fk != nullptr) {
          auto parent_table = binder_.Dequote(fk->clause.parent_table);
          if (!parent_table.has_value()) {
            return std::unexpected(parent_table.error());
          }
          if (!fk->clause.parent_columns.empty() && fk->clause.parent_columns.size() != 1U) {
            return std::unexpected(binder_.BinderError(
                BindErrorCode::InvalidInput, constraint.span,
                "foreign key on " + column_names_[col_idx] +
                    " should reference only one column of table " + *parent_table));
          }
          for (const SourceSpan col_span : fk->clause.parent_columns) {
            if (auto pcol = binder_.Dequote(col_span); !pcol.has_value()) {
              return std::unexpected(pcol.error());
            }
          }
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> BindTableConstraints() {
    for (const TableConstraint& constraint : table_.constraints) {
      if (const auto* primary = std::get_if<PrimaryKeyTableConstraint>(&constraint.payload);
          primary != nullptr) {
        auto terms = ResolveConstraintTerms(primary->terms);
        if (!terms.has_value()) {
          return std::unexpected(terms.error());
        }
        const std::optional<ColumnId> alias =
            terms->size() == 1U ? std::optional<ColumnId>{terms->front().column} : std::nullopt;
        if (auto ok = RegisterPrimaryKey(PrimaryKeySpec{
                .terms = std::move(*terms),
                .conflict = primary->conflict,
                .has_autoinc = primary->autoincrement,
                .possible_alias = alias,
                .declared_desc = false,
                .span = constraint.span,
            });
            !ok.has_value()) {
          return ok;
        }
      } else if (const auto* unique = std::get_if<UniqueTableConstraint>(&constraint.payload);
                 unique != nullptr) {
        auto terms = ResolveConstraintTerms(unique->terms);
        if (!terms.has_value()) {
          return std::unexpected(terms.error());
        }
        if (auto ok = AddAutoIndex(false, unique->conflict, std::move(*terms), constraint.span);
            !ok.has_value()) {
          return ok;
        }
      } else if (const auto* check = std::get_if<CheckTableConstraint>(&constraint.payload);
                 check != nullptr) {
        if (auto ok = binder_.ValidateCreateCheckExpression(check->expression, column_names_,
                                                            !table_.without_rowid);
            !ok.has_value()) {
          return ok;
        }
      } else if (const auto* fk = std::get_if<ForeignKeyTableConstraint>(&constraint.payload);
                 fk != nullptr) {
        if (!fk->clause.parent_columns.empty() &&
            fk->clause.parent_columns.size() != fk->columns.size()) {
          return std::unexpected(binder_.BinderError(
              BindErrorCode::InvalidInput, constraint.span,
              "number of columns in foreign key does not match the number of columns in "
              "the referenced table"));
        }
        if (auto parent_table = binder_.Dequote(fk->clause.parent_table);
            !parent_table.has_value()) {
          return std::unexpected(parent_table.error());
        }
        for (const SourceSpan col_span : fk->columns) {
          auto col_name = binder_.Dequote(col_span);
          if (!col_name.has_value()) {
            return std::unexpected(col_name.error());
          }
          if (!FindColumn(*col_name).has_value()) {
            return std::unexpected(binder_.BinderError(
                BindErrorCode::NoSuchColumn, col_span,
                "unknown column \"" + *col_name + "\" in foreign key definition"));
          }
        }
        for (const SourceSpan col_span : fk->clause.parent_columns) {
          if (auto pcol = binder_.Dequote(col_span); !pcol.has_value()) {
            return std::unexpected(pcol.error());
          }
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> ValidateGeneratedColumnsAndCycles() const {
    if (non_generated_count_ == 0U) {
      return std::unexpected(binder_.BinderError(BindErrorCode::InvalidInput, table_.span,
                                                 "must have at least one non-generated column"));
    }
    std::vector<std::vector<bool>> gen_deps(table_.columns.size());
    const auto mark_dep = [&](std::size_t col_idx, std::string_view cname) {
      if (const std::optional<ColumnId> dep = FindColumn(cname); dep.has_value()) {
        gen_deps[col_idx][dep->value] = true;
      }
    };
    for (std::size_t col_idx = 0; col_idx < table_.columns.size(); ++col_idx) {
      if (!column_generated_expr_[col_idx].has_value()) {
        continue;
      }
      if (auto ok = binder_.ValidateCreateGeneratedExpression(*column_generated_expr_[col_idx],
                                                              column_names_);
          !ok.has_value()) {
        return ok;
      }
      gen_deps[col_idx].assign(table_.columns.size(), false);
      std::vector<ExpressionId> stack{*column_generated_expr_[col_idx]};
      while (!stack.empty()) {
        const ExpressionId eid = stack.back();
        stack.pop_back();
        const Expression& e = binder_.tree_.expression(eid);
        if (const auto* ident = std::get_if<IdentifierExpression>(&e.payload);
            ident != nullptr && ident->name.parts.size() == 1U) {
          if (auto cname = binder_.Dequote(ident->name.parts.front()); cname.has_value()) {
            mark_dep(col_idx, *cname);
          }
        } else if (const auto* lit = std::get_if<LiteralExpression>(&e.payload);
                   lit != nullptr && lit->kind == LiteralKind::String) {
          const std::string_view tok = binder_.SpanText(lit->token);
          if (!tok.empty() && tok.front() == '"') {
            if (auto cname = binder_.Dequote(lit->token); cname.has_value()) {
              mark_dep(col_idx, *cname);
            }
          }
        } else {
          ForEachDirectExpressionChild(e, [&](ExpressionId child) { stack.push_back(child); });
        }
      }
    }

    std::vector<bool> available(table_.columns.size(), true);
    std::size_t remaining = 0U;
    for (std::size_t c = 0; c < table_.columns.size(); ++c) {
      if (column_is_generated_[c]) {
        available[c] = false;
        ++remaining;
      }
    }
    while (remaining > 0U) {
      bool progressed = false;
      for (std::size_t c = 0; c < table_.columns.size(); ++c) {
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
        for (std::size_t c = 0; c < table_.columns.size(); ++c) {
          if (!available[c]) {
            return std::unexpected(
                binder_.BinderError(BindErrorCode::InvalidInput, table_.columns[c].span,
                                    "generated column loop on \"" + column_names_[c] + "\""));
          }
        }
      }
    }
    return {};
  }

  [[nodiscard]] BindExpected<void> FinalizeAutoIndexes() {
    if (deferred_without_rowid_primary_.has_value()) {
      if (auto ok = AddAutoIndex(true, deferred_without_rowid_primary_->conflict,
                                 std::move(deferred_without_rowid_primary_->terms),
                                 deferred_without_rowid_primary_->span);
          !ok.has_value()) {
        return ok;
      }
    }
    if (table_.without_rowid && !primary_seen_) {
      return std::unexpected(
          binder_.BinderError(BindErrorCode::InvalidInput, table_.span,
                              "PRIMARY KEY missing on table " + std::string{table_name_}));
    }

    output_.auto_indexes.reserve(pending_indexes_.size());
    for (PendingAutoIndex& pending : pending_indexes_) {
      if (table_.without_rowid && pending.is_primary_key) {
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
        term.rowid = rowid_alias_.has_value() && term.column == *rowid_alias_;
        if (!term.rowid && !column_not_null_[term.column.value]) {
          all_not_null = false;
        }
      }
      output_.auto_indexes.push_back(BoundCreateAutoIndex{
          .name = std::move(pending.name),
          .is_primary_key = pending.is_primary_key,
          .unique_not_null = all_not_null,
          .terms = std::move(pending.terms),
      });
    }
    output_.rowid_alias = rowid_alias_;
    output_.autoincrement = autoincrement_;
    output_.creates_sqlite_sequence =
        autoincrement_ &&
        !binder_.catalog_->FindTable("sqlite_sequence", target_db_index_).has_value();
    return {};
  }

  StatementBinder& binder_;
  const CreateTableStatement& table_;
  std::string_view table_name_;
  std::uint16_t target_db_index_;
  BoundCreateTable::Impl& output_;
  std::vector<std::string> column_names_;
  std::vector<std::string> column_collations_;
  std::vector<bool> column_not_null_;
  std::vector<bool> column_is_generated_;
  std::vector<std::optional<ExpressionId>> column_generated_expr_;
  std::size_t non_generated_count_ = 0U;
  std::vector<PendingAutoIndex> pending_indexes_;
  bool primary_seen_ = false;
  std::optional<ColumnId> rowid_alias_;
  bool autoincrement_ = false;
  std::optional<DeferredRowIdPrimary> deferred_without_rowid_primary_;
};

BindExpected<BoundCreateTable> StatementBinder::RunCreateTable() {
  const auto& table = std::get<CreateTableStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(initialized.error());
  }
  BindExpected<DecodedNameParts> parts = NameParts(table.name);
  if (!parts.has_value()) {
    return std::unexpected(parts.error());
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

  CreateTableBuilder builder{*this, table, table_name, target_db_index, *output};
  if (auto built = builder.Build(); !built.has_value()) {
    return std::unexpected(built.error());
  }
  return BoundCreateTable(std::move(output));
}

BindExpected<BoundCreateIndex> StatementBinder::RunCreateIndex() {
  const auto& index = std::get<CreateIndexStatement>(tree_.statement());
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return std::unexpected(environment.error());
  }

  BindExpected<DecodedNameParts> index_parts = NameParts(index.name);
  if (!index_parts.has_value()) {
    return std::unexpected(index_parts.error());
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
    return std::unexpected(table_parts.error());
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
      return std::unexpected(valid_where.error());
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
        return std::unexpected(column_parts.error());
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
        return std::unexpected(decoded.error());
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
          return std::unexpected(decoded.error());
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
        return std::unexpected(valid_expr.error());
      }
      std::string collation_name{"BINARY"};
      if (collation_span.has_value()) {
        BindExpected<std::string> decoded = Dequote(*collation_span);
        if (!decoded.has_value()) {
          return std::unexpected(decoded.error());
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
      return std::unexpected(bound.error());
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
        return std::unexpected(valid_lit.error());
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
        return std::unexpected(col_name.error());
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
        return std::unexpected(name.error());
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
        return std::unexpected(fn_name.error());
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
