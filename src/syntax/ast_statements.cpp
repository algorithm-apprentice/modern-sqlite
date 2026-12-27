#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "ast_validator_internal.hpp"

namespace modern_sqlite::syntax_detail {

Status AstValidator::ValidateIndexedTerm(const IndexedTerm& term, SourceSpan owner) {
  const Status span_status = ValidateContainedSpan(term.span, owner);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (!IsValid(term.order)) {
    return std::unexpected(Error::Misuse("indexed term sort order is invalid"));
  }
  const Status expression_status = ReferenceExpression(term.expression, term.span, std::nullopt);
  if (!expression_status.has_value()) {
    return expression_status;
  }
  const Status collation_status = ValidateOptionalSpan(term.collation, term.span);
  if (!collation_status.has_value()) {
    return collation_status;
  }
  if (term.collation.has_value() &&
      expressions_[term.expression.value].span.end() > term.collation->begin()) {
    return std::unexpected(Error::Misuse("indexed term collation must follow its expression"));
  }
  return {};
}

Status AstValidator::ValidateIndexedTerms(std::span<const IndexedTerm> terms, SourceSpan owner) {
  if (terms.empty()) {
    return std::unexpected(Error::Misuse("key or index requires at least one indexed term"));
  }
  ByteOffset previous_end = owner.begin();
  for (const IndexedTerm& term : terms) {
    const Status term_status = ValidateIndexedTerm(term, owner);
    if (!term_status.has_value()) {
      return term_status;
    }
    if (term.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("indexed terms must be in source order"));
    }
    previous_end = term.span.end();
  }
  return {};
}

Status AstValidator::ValidateForeignKeyClause(const ForeignKeyClause& clause,
                                              SourceSpan parent_span) {
  const Status span_status = ValidateContainedSpan(clause.span, parent_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  const Status table_status = ValidateContainedSpan(clause.parent_table, clause.span);
  if (!table_status.has_value()) {
    return table_status;
  }
  if (!IsValid(clause.on_delete) || !IsValid(clause.on_update) || !IsValid(clause.deferrable)) {
    return std::unexpected(Error::Misuse("foreign-key clause attributes are invalid"));
  }
  ByteOffset previous_end = clause.parent_table.end();
  for (const SourceSpan col : clause.parent_columns) {
    const Status col_status = ValidateContainedSpan(col, clause.span);
    if (!col_status.has_value()) {
      return col_status;
    }
    if (col.begin() < previous_end) {
      return std::unexpected(Error::Misuse("foreign-key parent columns must be in source order"));
    }
    previous_end = col.end();
  }
  return {};
}

Status AstValidator::ValidateColumnConstraint(const ColumnConstraint& constraint,
                                              SourceSpan column_span) {
  const Status span_status = ValidateContainedSpan(constraint.span, column_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  const Status name_status = ValidateOptionalSpan(constraint.name, constraint.span);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (constraint.payload.valueless_by_exception()) {
    return std::unexpected(Error::Misuse("column constraint variant must contain a value"));
  }

  return std::visit(
      Overloaded{
          [](const PrimaryKeyColumnConstraint& primary_key) -> Status {
            if (!IsValid(primary_key.order) || !IsValid(primary_key.conflict)) {
              return std::unexpected(Error::Misuse("primary-key column constraint is invalid"));
            }
            return Status{};
          },
          [](const NullColumnConstraint& null_value) -> Status {
            if (!IsValid(null_value.conflict)) {
              return std::unexpected(Error::Misuse("null conflict action is invalid"));
            }
            return Status{};
          },
          [](const NotNullColumnConstraint& not_null) -> Status {
            if (!IsValid(not_null.conflict)) {
              return std::unexpected(Error::Misuse("not-null conflict action is invalid"));
            }
            return Status{};
          },
          [](const UniqueColumnConstraint& unique) -> Status {
            if (!IsValid(unique.conflict)) {
              return std::unexpected(Error::Misuse("unique conflict action is invalid"));
            }
            return Status{};
          },
          [this, &constraint](const CheckColumnConstraint& check) {
            return ReferenceExpression(check.expression, constraint.span, std::nullopt);
          },
          [this, &constraint](const DefaultColumnConstraint& default_value) {
            return ReferenceExpression(default_value.expression, constraint.span, std::nullopt);
          },
          [this, &constraint](const CollateColumnConstraint& collate) {
            return ValidateContainedSpan(collate.collation, constraint.span);
          },
          [this, &constraint](const ForeignKeyColumnConstraint& fk) {
            return ValidateForeignKeyClause(fk.clause, constraint.span);
          },
          [](const DeferrableColumnConstraint& deferrable) -> Status {
            if (!IsValid(deferrable.deferrable)) {
              return std::unexpected(Error::Misuse("deferrable column constraint is invalid"));
            }
            return Status{};
          },
          [this, &constraint](const GeneratedColumnConstraint& generated) -> Status {
            if (generated.storage != GeneratedColumnStorage::Virtual &&
                generated.storage != GeneratedColumnStorage::Stored) {
              return std::unexpected(Error::Misuse("generated column storage mode is invalid"));
            }
            return ReferenceExpression(generated.expression, constraint.span, std::nullopt);
          },
      },
      constraint.payload);
}

Status AstValidator::ValidateColumn(const ColumnDefinition& column, SourceSpan statement_span) {
  const Status span_status = ValidateContainedSpan(column.span, statement_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  const Status name_status = ValidateContainedSpan(column.name, column.span);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (column.name.begin() != column.span.begin()) {
    return std::unexpected(Error::Misuse("column definition must begin with its name"));
  }
  const Status type_status = ValidateOptionalSpan(column.type_name, column.span);
  if (!type_status.has_value()) {
    return type_status;
  }
  if (column.type_name.has_value() && column.name.end() > column.type_name->begin()) {
    return std::unexpected(Error::Misuse("column type must follow the column name"));
  }

  ByteOffset previous_end =
      column.type_name.has_value() ? column.type_name->end() : column.name.end();
  for (const ColumnConstraint& constraint : column.constraints) {
    const Status constraint_status = ValidateColumnConstraint(constraint, column.span);
    if (!constraint_status.has_value()) {
      return constraint_status;
    }
    if (constraint.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("column constraints must be in source order"));
    }
    previous_end = constraint.span.end();
  }
  if (previous_end != column.span.end()) {
    return std::unexpected(
        Error::Misuse("column definition span must end with its final component"));
  }
  return {};
}

Status AstValidator::ValidateTableConstraint(const TableConstraint& constraint,
                                             SourceSpan statement_span) {
  const Status span_status = ValidateContainedSpan(constraint.span, statement_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  const Status name_status = ValidateOptionalSpan(constraint.name, constraint.span);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (constraint.payload.valueless_by_exception()) {
    return std::unexpected(Error::Misuse("table constraint variant must contain a value"));
  }

  return std::visit(
      Overloaded{
          [this, &constraint](const PrimaryKeyTableConstraint& primary_key) -> Status {
            if (!IsValid(primary_key.conflict)) {
              return std::unexpected(Error::Misuse("primary-key conflict action is invalid"));
            }
            return ValidateIndexedTerms(primary_key.terms, constraint.span);
          },
          [this, &constraint](const UniqueTableConstraint& unique) -> Status {
            if (!IsValid(unique.conflict)) {
              return std::unexpected(Error::Misuse("unique conflict action is invalid"));
            }
            return ValidateIndexedTerms(unique.terms, constraint.span);
          },
          [this, &constraint](const CheckTableConstraint& check) {
            return ReferenceExpression(check.expression, constraint.span, std::nullopt);
          },
          [this, &constraint](const ForeignKeyTableConstraint& fk) -> Status {
            if (fk.columns.empty()) {
              return std::unexpected(
                  Error::Misuse("foreign-key constraint requires at least one column"));
            }
            ByteOffset prev = constraint.span.begin();
            for (const SourceSpan col : fk.columns) {
              const Status col_status = ValidateContainedSpan(col, constraint.span);
              if (!col_status.has_value()) {
                return col_status;
              }
              if (col.begin() < prev) {
                return std::unexpected(
                    Error::Misuse("foreign-key columns must be in source order"));
              }
              prev = col.end();
            }
            if (fk.clause.span.begin() < prev) {
              return std::unexpected(
                  Error::Misuse("foreign-key REFERENCES clause must follow child columns"));
            }
            return ValidateForeignKeyClause(fk.clause, constraint.span);
          },
      },
      constraint.payload);
}

Status AstValidator::ValidateCreateTable(const CreateTableStatement& table) {
  const Status root_status = ValidateRootSpan(table.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status name_status = ValidateName(table.name, table.span, 2U);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (table.as_query.has_value()) {
    if (!table.columns.empty() || !table.constraints.empty() || table.without_rowid ||
        table.strict) {
      return std::unexpected(
          Error::Misuse("CREATE TABLE AS SELECT cannot include columns, constraints, or options"));
    }
    if (table.as_query->value >= select_queries_.size()) {
      return std::unexpected(
          Error::Misuse("CREATE TABLE AS SELECT query reference is out of range"));
    }
    if (query_reference_counts_[table.as_query->value] != 0U) {
      return std::unexpected(Error::Misuse("nested query must not have multiple owners"));
    }
    const SelectStatement& query = select_queries_[table.as_query->value];
    if (!Contains(table.span, query.span) || query.span.begin() < table.name.span.end() ||
        query.span.end() != table.span.end()) {
      return std::unexpected(Error::Misuse(
          "CREATE TABLE AS SELECT query must follow table name and end the statement"));
    }
    query_reference_counts_[table.as_query->value] = 1U;
    ++nested_query_depth_;
    const Status status = ValidateSelect(query);
    --nested_query_depth_;
    return status;
  }
  if (table.columns.empty()) {
    return std::unexpected(Error::Misuse("create-table statement requires at least one column"));
  }

  ByteOffset previous_end = table.name.span.end();
  for (const ColumnDefinition& column : table.columns) {
    const Status column_status = ValidateColumn(column, table.span);
    if (!column_status.has_value()) {
      return column_status;
    }
    if (column.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("table columns must be in source order"));
    }
    previous_end = column.span.end();
  }
  for (const TableConstraint& constraint : table.constraints) {
    const Status constraint_status = ValidateTableConstraint(constraint, table.span);
    if (!constraint_status.has_value()) {
      return constraint_status;
    }
    if (constraint.span.begin() < previous_end) {
      return std::unexpected(
          Error::Misuse("table constraints must follow columns in source order"));
    }
    previous_end = constraint.span.end();
  }
  return {};
}

Status AstValidator::ValidateCreateIndex(const CreateIndexStatement& index) {
  const Status root_status = ValidateRootSpan(index.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status name_status = ValidateName(index.name, index.span, 2U);
  if (!name_status.has_value()) {
    return name_status;
  }
  const Status table_status = ValidateName(index.table, index.span, 1U);
  if (!table_status.has_value()) {
    return table_status;
  }
  const Status terms_status = ValidateIndexedTerms(index.terms, index.span);
  if (!terms_status.has_value()) {
    return terms_status;
  }
  if (index.where.has_value()) {
    return ReferenceExpression(*index.where, index.span, std::nullopt);
  }
  return {};
}

Status AstValidator::ValidateCreateView(const CreateViewStatement& view) {
  const Status root_status = ValidateRootSpan(view.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status name_status = ValidateName(view.name, view.span, 2U);
  if (!name_status.has_value()) {
    return name_status;
  }
  ByteOffset previous_end = view.name.span.end();
  for (const SourceSpan column : view.columns) {
    const Status column_status = ValidateContainedSpan(column, view.span);
    if (!column_status.has_value()) {
      return column_status;
    }
    if (column.begin() < previous_end) {
      return std::unexpected(Error::Misuse("CREATE VIEW columns must be in source order"));
    }
    previous_end = column.end();
  }
  if (view.query.value >= select_queries_.size()) {
    return std::unexpected(Error::Misuse("CREATE VIEW query reference is out of range"));
  }
  if (query_reference_counts_[view.query.value] != 0U) {
    return std::unexpected(Error::Misuse("nested query must not have multiple owners"));
  }
  const SelectStatement& query = select_queries_[view.query.value];
  if (!Contains(view.span, query.span) || query.span.begin() < previous_end ||
      query.span.end() != view.span.end()) {
    return std::unexpected(
        Error::Misuse("CREATE VIEW query must follow header and end the statement"));
  }
  query_reference_counts_[view.query.value] = 1U;
  ++nested_query_depth_;
  const Status status = ValidateSelect(query);
  --nested_query_depth_;
  return status;
}

Status AstValidator::ValidateCreateVirtualTable(const CreateVirtualTableStatement& vtab) {
  const Status root_status = ValidateRootSpan(vtab.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status name_status = ValidateName(vtab.name, vtab.span, 2U);
  if (!name_status.has_value()) {
    return name_status;
  }
  const Status module_status = ValidateContainedSpan(vtab.module_name, vtab.span);
  if (!module_status.has_value()) {
    return module_status;
  }
  if (vtab.module_name.begin() < vtab.name.span.end()) {
    return std::unexpected(
        Error::Misuse("CREATE VIRTUAL TABLE module name must follow table name"));
  }
  ByteOffset previous_end = vtab.module_name.end();
  for (const SourceSpan arg : vtab.module_arguments) {
    if (!arg.empty()) {
      const Status arg_status = ValidateContainedSpan(arg, vtab.span);
      if (!arg_status.has_value()) {
        return arg_status;
      }
      if (arg.begin() < previous_end) {
        return std::unexpected(
            Error::Misuse("CREATE VIRTUAL TABLE arguments must be in source order"));
      }
      previous_end = arg.end();
    }
  }
  return {};
}

Status AstValidator::ValidateCreateTrigger(const CreateTriggerStatement& trigger) {
  const Status root_status = ValidateRootSpan(trigger.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (!IsValid(trigger.timing) || !IsValid(trigger.event)) {
    return std::unexpected(Error::Misuse("CREATE TRIGGER timing or event is invalid"));
  }
  const Status name_status = ValidateName(trigger.name, trigger.span, 2U);
  if (!name_status.has_value()) {
    return name_status;
  }
  ByteOffset previous_end = trigger.name.span.end();
  if (!trigger.update_columns.empty() && trigger.event != TriggerEvent::Update) {
    return std::unexpected(
        Error::Misuse("CREATE TRIGGER UPDATE OF columns require an UPDATE event"));
  }
  for (const SourceSpan column : trigger.update_columns) {
    const Status column_status = ValidateContainedSpan(column, trigger.span);
    if (!column_status.has_value()) {
      return column_status;
    }
    if (column.begin() < previous_end) {
      return std::unexpected(
          Error::Misuse("CREATE TRIGGER UPDATE OF columns must be in source order"));
    }
    previous_end = column.end();
  }
  const Status target_status = ValidateName(trigger.target, trigger.span, 2U);
  if (!target_status.has_value()) {
    return target_status;
  }
  if (trigger.target.span.begin() < previous_end) {
    return std::unexpected(Error::Misuse("CREATE TRIGGER target table is out of order"));
  }
  previous_end = trigger.target.span.end();
  if (trigger.when.has_value()) {
    const Status when_status = ReferenceExpression(*trigger.when, trigger.span, std::nullopt);
    if (!when_status.has_value()) {
      return when_status;
    }
    const SourceSpan when_span = expressions_[trigger.when->value].span;
    if (when_span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("CREATE TRIGGER WHEN expression is out of order"));
    }
    previous_end = when_span.end();
  }
  if (trigger.body.empty()) {
    return std::unexpected(Error::Misuse("CREATE TRIGGER requires at least one body statement"));
  }
  for (const TriggerBodyStatement& body_stmt : trigger.body) {
    const Status body_status = std::visit(
        Overloaded{
            [&](SelectQueryId query_id) -> Status {
              if (query_id.value >= select_queries_.size()) {
                return std::unexpected(
                    Error::Misuse("trigger body SELECT query reference is out of range"));
              }
              if (query_reference_counts_[query_id.value] != 0U) {
                return std::unexpected(Error::Misuse("nested query must not have multiple owners"));
              }
              const SelectStatement& query = select_queries_[query_id.value];
              if (!Contains(trigger.span, query.span) || query.span.begin() < previous_end) {
                return std::unexpected(
                    Error::Misuse("trigger body SELECT statement is out of order"));
              }
              query_reference_counts_[query_id.value] = 1U;
              ++nested_query_depth_;
              const Status status = ValidateSelect(query);
              --nested_query_depth_;
              previous_end = query.span.end();
              return status;
            },
            [&](const InsertStatement& insert) -> Status {
              if (!Contains(trigger.span, insert.span) || insert.span.begin() < previous_end) {
                return std::unexpected(
                    Error::Misuse("trigger body INSERT statement is out of order"));
              }
              const Status status = ValidateInsert(insert, false);
              previous_end = insert.span.end();
              return status;
            },
            [&](const UpdateStatement& update) -> Status {
              if (!Contains(trigger.span, update.span) || update.span.begin() < previous_end) {
                return std::unexpected(
                    Error::Misuse("trigger body UPDATE statement is out of order"));
              }
              const Status status = ValidateUpdate(update, false);
              previous_end = update.span.end();
              return status;
            },
            [&](const DeleteStatement& del) -> Status {
              if (!Contains(trigger.span, del.span) || del.span.begin() < previous_end) {
                return std::unexpected(
                    Error::Misuse("trigger body DELETE statement is out of order"));
              }
              const Status status = ValidateDelete(del, false);
              previous_end = del.span.end();
              return status;
            },
        },
        body_stmt);
    if (!body_status.has_value()) {
      return body_status;
    }
  }
  return {};
}

Status AstValidator::ValidateDrop(const DropStatement& drop) const {
  const Status root_status = ValidateRootSpan(drop.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (!IsValid(drop.kind)) {
    return std::unexpected(Error::Misuse("DROP object kind is invalid"));
  }
  const Status name_status = ValidateName(drop.name, drop.span, 2U);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (drop.name.span.end() != drop.span.end()) {
    return std::unexpected(Error::Misuse("DROP target name must end the statement"));
  }
  return {};
}

Status AstValidator::ValidateReindex(const ReindexStatement& reindex) const {
  const Status root_status = ValidateRootSpan(reindex.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (reindex.target.has_value()) {
    const Status name_status = ValidateName(*reindex.target, reindex.span, 2U);
    if (!name_status.has_value()) {
      return name_status;
    }
    if (reindex.target->span.end() != reindex.span.end()) {
      return std::unexpected(Error::Misuse("REINDEX target name must end the statement"));
    }
  }
  return {};
}

Status AstValidator::ValidatePragma(const PragmaStatement& pragma) const {
  const Status root_status = ValidateRootSpan(pragma.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status name_status = ValidateName(pragma.name, pragma.span, 2U);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (pragma.has_value) {
    if (!pragma.value.has_value()) {
      return std::unexpected(Error::Misuse("PRAGMA with value flag requires a value span"));
    }
    const Status val_status = ValidateContainedSpan(*pragma.value, pragma.span);
    if (!val_status.has_value()) {
      return val_status;
    }
    if (pragma.value->begin() < pragma.name.span.end()) {
      return std::unexpected(Error::Misuse("PRAGMA value must follow pragma name"));
    }
    return {};
  }
  if (pragma.value.has_value()) {
    return std::unexpected(Error::Misuse("PRAGMA without value flag must not carry a value span"));
  }
  if (pragma.name.span.end() != pragma.span.end()) {
    return std::unexpected(Error::Misuse("PRAGMA name must end a value-free PRAGMA statement"));
  }
  return {};
}

Status AstValidator::ValidateAlterTable(const AlterTableStatement& alter) {
  const Status root_status = ValidateRootSpan(alter.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status table_status = ValidateName(alter.table, alter.span, 2U);
  if (!table_status.has_value()) {
    return table_status;
  }
  if (alter.action.valueless_by_exception()) {
    return std::unexpected(Error::Misuse("ALTER TABLE action must contain a value"));
  }
  return std::visit(
      Overloaded{
          [&](const AlterTableRenameTable& rename) -> Status {
            const Status name_status = ValidateContainedSpan(rename.new_name, alter.span);
            if (!name_status.has_value()) {
              return name_status;
            }
            if (rename.new_name.begin() < alter.table.span.end()) {
              return std::unexpected(
                  Error::Misuse("ALTER TABLE RENAME TO name must follow table name"));
            }
            return {};
          },
          [&](const AlterTableRenameColumn& rename) -> Status {
            const Status old_status = ValidateContainedSpan(rename.old_name, alter.span);
            if (!old_status.has_value()) {
              return old_status;
            }
            const Status new_status = ValidateContainedSpan(rename.new_name, alter.span);
            if (!new_status.has_value()) {
              return new_status;
            }
            if (rename.old_name.begin() < alter.table.span.end() ||
                rename.new_name.begin() < rename.old_name.end()) {
              return std::unexpected(
                  Error::Misuse("ALTER TABLE RENAME COLUMN spans must be in source order"));
            }
            return {};
          },
          [&](const AlterTableAddColumn& add) -> Status {
            const Status col_status = ValidateColumn(add.column, alter.span);
            if (!col_status.has_value()) {
              return col_status;
            }
            if (add.column.span.begin() < alter.table.span.end()) {
              return std::unexpected(
                  Error::Misuse("ALTER TABLE ADD COLUMN definition must follow table name"));
            }
            return {};
          },
          [&](const AlterTableDropColumn& drop) -> Status {
            const Status col_status = ValidateContainedSpan(drop.column_name, alter.span);
            if (!col_status.has_value()) {
              return col_status;
            }
            if (drop.column_name.begin() < alter.table.span.end()) {
              return std::unexpected(
                  Error::Misuse("ALTER TABLE DROP COLUMN name must follow table name"));
            }
            return {};
          },
      },
      alter.action);
}

Status AstValidator::ValidateAnalyze(const AnalyzeStatement& analyze) {
  const Status root_status = ValidateRootSpan(analyze.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (!analyze.target.has_value()) {
    return {};
  }
  return ValidateName(*analyze.target, analyze.span, 2U);
}

Status AstValidator::ValidateReturningClause(std::span<const ResultColumn> returning,
                                             SourceSpan statement_span, ByteOffset& previous_end) {
  for (const ResultColumn& column : returning) {
    const Status column_status = ValidateResultColumn(column, statement_span);
    if (!column_status.has_value()) {
      return column_status;
    }
    if (column.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("RETURNING columns must be in source order"));
    }
    previous_end = column.span.end();
  }
  return {};
}

Status AstValidator::ValidateUpdateAssignment(const UpdateAssignment& assignment,
                                              SourceSpan owner_span, ByteOffset& previous_end) {
  const Status span_status = ValidateContainedSpan(assignment.span, owner_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (assignment.span.begin() < previous_end) {
    return std::unexpected(Error::Misuse("update assignments must be in source order"));
  }
  const Status column_status = ValidateContainedSpan(assignment.column, assignment.span);
  if (!column_status.has_value()) {
    return column_status;
  }
  ByteOffset lhs_end = assignment.column.end();
  if (assignment.columns.empty()) {
    if (assignment.column.begin() != assignment.span.begin()) {
      return std::unexpected(Error::Misuse("update assignment must begin with its column"));
    }
    if (!assignment.tuple_expressions.empty()) {
      return std::unexpected(
          Error::Misuse("single-column update assignment must not have tuple expressions"));
    }
  } else {
    if (assignment.column != assignment.columns.front()) {
      return std::unexpected(
          Error::Misuse("column-list assignment column must match its first entry"));
    }
    ByteOffset col_prev = assignment.span.begin();
    for (const SourceSpan col : assignment.columns) {
      const Status cs = ValidateContainedSpan(col, assignment.span);
      if (!cs.has_value()) {
        return cs;
      }
      if (col.empty() || col.begin() < col_prev) {
        return std::unexpected(
            Error::Misuse("update assignment column list must be in source order"));
      }
      col_prev = col.end();
    }
    lhs_end = col_prev;
  }
  if (!assignment.tuple_expressions.empty()) {
    if (assignment.expression != assignment.tuple_expressions.front()) {
      return std::unexpected(
          Error::Misuse("tuple assignment expression must match its first entry"));
    }
    ByteOffset expr_prev = lhs_end;
    for (const ExpressionId expr_id : assignment.tuple_expressions) {
      const Status expr_status = ReferenceExpression(expr_id, assignment.span, std::nullopt);
      if (!expr_status.has_value()) {
        return expr_status;
      }
      const SourceSpan expr_span = expressions_[expr_id.value].span;
      if (expr_span.begin() < expr_prev) {
        return std::unexpected(
            Error::Misuse("tuple assignment expressions must be in source order"));
      }
      expr_prev = expr_span.end();
    }
  } else {
    const Status expression_status =
        ReferenceExpression(assignment.expression, assignment.span, std::nullopt);
    if (!expression_status.has_value()) {
      return expression_status;
    }
    const SourceSpan expression_span = expressions_[assignment.expression.value].span;
    if (lhs_end > expression_span.begin() || expression_span.end() != assignment.span.end()) {
      return std::unexpected(Error::Misuse("update assignment spans are not ordered"));
    }
  }
  previous_end = assignment.span.end();
  return {};
}

Status AstValidator::ValidateUpsertClause(const UpsertClause& upsert, SourceSpan statement_span,
                                          ByteOffset& previous_end) {
  const Status span_status = ValidateContainedSpan(upsert.span, statement_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (upsert.span.begin() < previous_end) {
    return std::unexpected(Error::Misuse("UPSERT clauses must be in source order"));
  }
  if (upsert.conflict_target.empty() && upsert.target_where.has_value()) {
    return std::unexpected(
        Error::Misuse("catch-all UPSERT clause must not have a target WHERE clause"));
  }
  if (!upsert.conflict_target.empty()) {
    const Status target_status = ValidateIndexedTerms(upsert.conflict_target, upsert.span);
    if (!target_status.has_value()) {
      return target_status;
    }
  }
  if (upsert.target_where.has_value()) {
    const Status where_status =
        ReferenceExpression(*upsert.target_where, upsert.span, std::nullopt);
    if (!where_status.has_value()) {
      return where_status;
    }
  }
  if (upsert.is_do_update) {
    if (upsert.update_assignments.empty()) {
      return std::unexpected(Error::Misuse("UPSERT DO UPDATE requires at least one assignment"));
    }
    ByteOffset assign_end = upsert.span.begin();
    for (const UpdateAssignment& assignment : upsert.update_assignments) {
      const Status a_status = ValidateUpdateAssignment(assignment, upsert.span, assign_end);
      if (!a_status.has_value()) {
        return a_status;
      }
    }
    if (upsert.update_where.has_value()) {
      const Status uw_status = ReferenceExpression(*upsert.update_where, upsert.span, std::nullopt);
      if (!uw_status.has_value()) {
        return uw_status;
      }
    }
  } else if (!upsert.update_assignments.empty() || upsert.update_where.has_value()) {
    return std::unexpected(
        Error::Misuse("UPSERT DO NOTHING must not have update assignments or WHERE clause"));
  }
  previous_end = upsert.span.end();
  return {};
}

Status AstValidator::ValidateInsert(const InsertStatement& insert, bool is_root) {
  const Status root_status =
      is_root ? ValidateRootSpan(insert.span) : ValidateRequiredSpan(insert.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (!IsValid(insert.conflict)) {
    return std::unexpected(Error::Misuse("insert conflict action is invalid"));
  }
  if (insert.with_clause.has_value()) {
    const SourceSpan with_span = insert.with_clause->span;
    const Status with_status = ValidateWithClause(*insert.with_clause, insert.span);
    if (!with_status.has_value()) {
      return with_status;
    }
    if (insert.table.span.begin() < with_span.end()) {
      return std::unexpected(Error::Misuse("INSERT WITH clause must precede its table"));
    }
  }
  const Status table_status = ValidateName(insert.table, insert.span, 2U);
  if (!table_status.has_value()) {
    return table_status;
  }
  ByteOffset previous_end = insert.table.span.end();
  if (insert.alias.has_value()) {
    const Status alias_status = ValidateContainedSpan(*insert.alias, insert.span);
    if (!alias_status.has_value()) {
      return alias_status;
    }
    if (insert.alias->begin() < previous_end) {
      return std::unexpected(Error::Misuse("insert table alias must follow the table name"));
    }
    previous_end = insert.alias->end();
  }
  for (const SourceSpan column : insert.columns) {
    const Status column_status = ValidateContainedSpan(column, insert.span);
    if (!column_status.has_value()) {
      return column_status;
    }
    if (column.begin() < previous_end) {
      return std::unexpected(Error::Misuse("insert columns must be in source order"));
    }
    previous_end = column.end();
  }
  if (insert.source.valueless_by_exception()) {
    return std::unexpected(Error::Misuse("insert source variant must contain a value"));
  }
  const SourceSpan source_span =
      std::visit([](const auto& source) { return source.span; }, insert.source);
  if (source_span.begin() < previous_end) {
    return std::unexpected(Error::Misuse("insert source must follow its target columns"));
  }
  const Status source_status = std::visit(
      Overloaded{
          [this, &insert](const InsertValuesSource& values) -> Status {
            const Status span_status = ValidateContainedSpan(values.span, insert.span);
            if (!span_status.has_value()) {
              return span_status;
            }
            if (values.values.empty()) {
              return std::unexpected(Error::Misuse("insert values source must not be empty"));
            }
            ByteOffset previous_value_end = values.span.begin();
            for (const ExpressionId expression : values.values) {
              const Status status = ReferenceExpression(expression, values.span, std::nullopt);
              if (!status.has_value()) {
                return status;
              }
              const SourceSpan expression_span = expressions_[expression.value].span;
              if (expression_span.begin() < previous_value_end) {
                return std::unexpected(Error::Misuse("insert values must be in source order"));
              }
              previous_value_end = expression_span.end();
            }
            return Status{};
          },
          [this, &insert](const InsertSelectSource& select_source) -> Status {
            const Status span_status = ValidateContainedSpan(select_source.span, insert.span);
            if (!span_status.has_value()) {
              return span_status;
            }
            if (select_source.query.value >= select_queries_.size()) {
              return std::unexpected(
                  Error::Misuse("insert select query reference is out of range"));
            }
            if (query_reference_counts_[select_source.query.value] != 0U) {
              return std::unexpected(Error::Misuse("nested query must not have multiple owners"));
            }
            const SelectStatement& query = select_queries_[select_source.query.value];
            if (query.span != select_source.span) {
              return std::unexpected(
                  Error::Misuse("insert select source span must match its query"));
            }
            query_reference_counts_[select_source.query.value] = 1U;
            ++nested_query_depth_;
            const Status query_status = ValidateSelect(query);
            --nested_query_depth_;
            return query_status;
          },
          [this, &insert](const InsertDefaultValuesSource& defaults) {
            return ValidateContainedSpan(defaults.span, insert.span);
          },
      },
      insert.source);
  if (!source_status.has_value()) {
    return source_status;
  }
  previous_end = source_span.end();
  if (std::holds_alternative<InsertDefaultValuesSource>(insert.source) && !insert.upserts.empty()) {
    return std::unexpected(
        Error::Misuse("INSERT DEFAULT VALUES must not have an ON CONFLICT clause"));
  }
  bool saw_catch_all = false;
  for (const UpsertClause& upsert : insert.upserts) {
    if (saw_catch_all) {
      return std::unexpected(
          Error::Misuse("UPSERT clauses must not follow a catch-all ON CONFLICT clause"));
    }
    const Status upsert_status = ValidateUpsertClause(upsert, insert.span, previous_end);
    if (!upsert_status.has_value()) {
      return upsert_status;
    }
    if (upsert.conflict_target.empty()) {
      saw_catch_all = true;
    }
  }
  if (!insert.returning.empty()) {
    const Status ret_status = ValidateReturningClause(insert.returning, insert.span, previous_end);
    if (!ret_status.has_value()) {
      return ret_status;
    }
  }
  if (previous_end != insert.span.end()) {
    return std::unexpected(Error::Misuse("insert final clause must end the statement"));
  }
  return {};
}

Status AstValidator::ValidateUpdate(const UpdateStatement& update, bool is_root) {
  const Status root_status =
      is_root ? ValidateRootSpan(update.span) : ValidateRequiredSpan(update.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (!IsValid(update.conflict)) {
    return std::unexpected(Error::Misuse("update conflict action is invalid"));
  }
  if (update.with_clause.has_value()) {
    const SourceSpan with_span = update.with_clause->span;
    const Status with_status = ValidateWithClause(*update.with_clause, update.span);
    if (!with_status.has_value()) {
      return with_status;
    }
    if (update.table.span.begin() < with_span.end()) {
      return std::unexpected(Error::Misuse("UPDATE WITH clause must precede its table"));
    }
  }
  const Status table_status = ValidateName(update.table, update.span, 2U);
  if (!table_status.has_value()) {
    return table_status;
  }
  if (update.assignments.empty()) {
    return std::unexpected(Error::Misuse("update statement requires at least one assignment"));
  }
  ByteOffset previous_end = update.table.span.end();
  if (update.alias.has_value()) {
    const Status alias_status = ValidateContainedSpan(*update.alias, update.span);
    if (!alias_status.has_value()) {
      return alias_status;
    }
    if (update.alias->begin() < previous_end) {
      return std::unexpected(Error::Misuse("update alias must follow its table name"));
    }
    previous_end = update.alias->end();
  }
  const Status hint_status = ValidateIndexHint(update.index_hint, update.span, previous_end);
  if (!hint_status.has_value()) {
    return hint_status;
  }
  for (const UpdateAssignment& assignment : update.assignments) {
    const Status assign_status = ValidateUpdateAssignment(assignment, update.span, previous_end);
    if (!assign_status.has_value()) {
      return assign_status;
    }
  }
  if (!update.from.empty()) {
    if (update.from.size() > kMaximumSelectSources) {
      return std::unexpected(Error::Misuse("update FROM source count exceeds the join limit"));
    }
    if (!update.from_span.has_value()) {
      return std::unexpected(Error::Misuse("update FROM clause is missing its span"));
    }
    const Status from_span_status = ValidateContainedSpan(*update.from_span, update.span);
    if (!from_span_status.has_value()) {
      return from_span_status;
    }
    if (update.from_span->begin() < previous_end) {
      return std::unexpected(Error::Misuse("update FROM clause must follow assignments"));
    }
    ByteOffset from_end = update.from_span->begin();
    for (std::size_t index = 0U; index < update.from.size(); ++index) {
      const TableSource& source = update.from[index];
      const Status source_status = ValidateTableSource(source, *update.from_span);
      if (!source_status.has_value()) {
        return source_status;
      }
      if (source.span.begin() < from_end) {
        return std::unexpected(Error::Misuse("update FROM clause is out of order"));
      }
      if (index == 0U) {
        if (source.join != SourceJoinKind::First || source.join_span.has_value() ||
            source.natural) {
          return std::unexpected(Error::Misuse("first update FROM source has a join operator"));
        }
      } else {
        if ((source.join != SourceJoinKind::Comma && source.join != SourceJoinKind::Cross &&
             source.join != SourceJoinKind::Inner && source.join != SourceJoinKind::Left &&
             source.join != SourceJoinKind::Right && source.join != SourceJoinKind::Full) ||
            !source.join_span.has_value()) {
          return std::unexpected(
              Error::Misuse("joined update FROM source has an invalid operator"));
        }
        const Status joined_span = ValidateContainedSpan(*source.join_span, *update.from_span);
        if (!joined_span.has_value()) {
          return joined_span;
        }
        if (source.join_span->empty() || source.join_span->begin() < from_end ||
            source.join_span->end() > source.span.begin()) {
          return std::unexpected(Error::Misuse("update FROM join operator is out of order"));
        }
      }
      from_end = source.span.end();
      if (source.using_clause.has_value()) {
        if (source.on.has_value()) {
          return std::unexpected(Error::Misuse("source cannot have both ON and USING clauses"));
        }
        const JoinUsingClause& using_clause = *source.using_clause;
        const Status using_status = ValidateContainedSpan(using_clause.span, source.span);
        if (!using_status.has_value()) {
          return using_status;
        }
        const ByteOffset source_target_end =
            source.subquery_span.has_value() ? source.subquery_span->end() : source.name.span.end();
        const ByteOffset source_name_end =
            source.alias.has_value() ? source.alias->end() : source_target_end;
        if (using_clause.columns.empty() || using_clause.span.begin() < source_name_end) {
          return std::unexpected(Error::Misuse("source USING clause is empty or out of order"));
        }
        ByteOffset column_end = using_clause.span.begin();
        for (const SourceSpan column : using_clause.columns) {
          const Status col_status = ValidateContainedSpan(column, using_clause.span);
          if (!col_status.has_value()) {
            return col_status;
          }
          if (column.empty() || column.begin() < column_end) {
            return std::unexpected(Error::Misuse("source USING columns are empty or out of order"));
          }
          column_end = column.end();
        }
      }
      if (source.on.has_value()) {
        const Status on_status = ReferenceExpression(*source.on, source.span, std::nullopt);
        if (!on_status.has_value()) {
          return on_status;
        }
        const ByteOffset source_target_end =
            source.subquery_span.has_value() ? source.subquery_span->end() : source.name.span.end();
        const ByteOffset source_name_end =
            source.alias.has_value() ? source.alias->end() : source_target_end;
        if (expressions_[source.on->value].span.begin() < source_name_end) {
          return std::unexpected(Error::Misuse("source ON condition is out of order"));
        }
      }
    }
    previous_end = update.from_span->end();
  } else if (update.from_span.has_value()) {
    return std::unexpected(Error::Misuse("empty update FROM clause must not carry a span"));
  }
  if (update.where.has_value()) {
    const Status where_status = ReferenceExpression(*update.where, update.span, std::nullopt);
    if (!where_status.has_value()) {
      return where_status;
    }
    const SourceSpan where_span = expressions_[update.where->value].span;
    if (where_span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("update predicate must follow assignments"));
    }
    previous_end = where_span.end();
  }
  if (!update.returning.empty()) {
    const Status ret_status = ValidateReturningClause(update.returning, update.span, previous_end);
    if (!ret_status.has_value()) {
      return ret_status;
    }
  }
  if (previous_end != update.span.end()) {
    return std::unexpected(Error::Misuse("final update clause must end the statement"));
  }
  return {};
}

Status AstValidator::ValidateDelete(const DeleteStatement& delete_statement, bool is_root) {
  const Status root_status = is_root ? ValidateRootSpan(delete_statement.span)
                                     : ValidateRequiredSpan(delete_statement.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (delete_statement.with_clause.has_value()) {
    const SourceSpan with_span = delete_statement.with_clause->span;
    const Status with_status =
        ValidateWithClause(*delete_statement.with_clause, delete_statement.span);
    if (!with_status.has_value()) {
      return with_status;
    }
    if (delete_statement.table.span.begin() < with_span.end()) {
      return std::unexpected(Error::Misuse("DELETE WITH clause must precede its table"));
    }
  }
  const Status table_status = ValidateName(delete_statement.table, delete_statement.span, 2U);
  if (!table_status.has_value()) {
    return table_status;
  }
  ByteOffset previous_end = delete_statement.table.span.end();
  if (delete_statement.alias.has_value()) {
    const Status alias_status =
        ValidateContainedSpan(*delete_statement.alias, delete_statement.span);
    if (!alias_status.has_value()) {
      return alias_status;
    }
    if (delete_statement.alias->begin() < previous_end) {
      return std::unexpected(Error::Misuse("delete alias must follow its table name"));
    }
    previous_end = delete_statement.alias->end();
  }
  const Status hint_status =
      ValidateIndexHint(delete_statement.index_hint, delete_statement.span, previous_end);
  if (!hint_status.has_value()) {
    return hint_status;
  }
  if (delete_statement.where.has_value()) {
    const Status where_status =
        ReferenceExpression(*delete_statement.where, delete_statement.span, std::nullopt);
    if (!where_status.has_value()) {
      return where_status;
    }
    const SourceSpan where_span = expressions_[delete_statement.where->value].span;
    if (where_span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("delete predicate must follow the table"));
    }
    previous_end = where_span.end();
  }
  if (!delete_statement.returning.empty()) {
    const Status ret_status =
        ValidateReturningClause(delete_statement.returning, delete_statement.span, previous_end);
    if (!ret_status.has_value()) {
      return ret_status;
    }
  }
  if (previous_end != delete_statement.span.end()) {
    return std::unexpected(Error::Misuse("final delete clause must end the statement"));
  }
  return {};
}

Status AstValidator::ValidateTransaction(SourceSpan span) const { return ValidateRootSpan(span); }

Status AstValidator::ValidateBegin(const BeginTransactionStatement& transaction) const {
  if (!IsValid(transaction.mode)) {
    return std::unexpected(Error::Misuse("begin-transaction mode is invalid"));
  }
  return ValidateTransaction(transaction.span);
}

Status AstValidator::ValidateCommit(const CommitTransactionStatement& transaction) const {
  if (!IsValid(transaction.syntax)) {
    return std::unexpected(Error::Misuse("commit-transaction syntax is invalid"));
  }
  return ValidateTransaction(transaction.span);
}

Status AstValidator::ValidateSavepoint(SourceSpan span, SourceSpan name) const {
  const Status root_status = ValidateRootSpan(span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status name_status = ValidateContainedSpan(name, span);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (name.begin() <= span.begin() || name.end() != span.end()) {
    return std::unexpected(Error::Misuse("savepoint name must be the final statement component"));
  }
  return {};
}

Status AstValidator::ValidateAttach(const AttachDatabaseStatement& attach) {
  const Status root_status = ValidateRootSpan(attach.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status expr_status = ReferenceExpression(attach.file_expression, attach.span, std::nullopt);
  if (!expr_status.has_value()) {
    return expr_status;
  }
  const Status name_status = ValidateContainedSpan(attach.schema_name, attach.span);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (attach.schema_name.begin() <= attach.span.begin() ||
      attach.schema_name.end() != attach.span.end()) {
    return std::unexpected(
        Error::Misuse("ATTACH schema name must be the final statement component"));
  }
  return {};
}

Status AstValidator::ValidateDetach(const DetachDatabaseStatement& detach) const {
  const Status root_status = ValidateRootSpan(detach.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  const Status name_status = ValidateContainedSpan(detach.schema_name, detach.span);
  if (!name_status.has_value()) {
    return name_status;
  }
  if (detach.schema_name.begin() <= detach.span.begin() ||
      detach.schema_name.end() != detach.span.end()) {
    return std::unexpected(
        Error::Misuse("DETACH schema name must be the final statement component"));
  }
  return {};
}

Status AstValidator::ValidateVacuum(const VacuumStatement& vacuum) {
  const Status root_status = ValidateRootSpan(vacuum.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (vacuum.schema_name.has_value()) {
    const Status name_status = ValidateContainedSpan(*vacuum.schema_name, vacuum.span);
    if (!name_status.has_value()) {
      return name_status;
    }
    if (vacuum.schema_name->begin() <= vacuum.span.begin()) {
      return std::unexpected(Error::Misuse("VACUUM schema name must follow VACUUM keyword"));
    }
    if (!vacuum.into_expression.has_value() && vacuum.schema_name->end() != vacuum.span.end()) {
      return std::unexpected(
          Error::Misuse("VACUUM schema name must end statement when INTO is omitted"));
    }
  }
  if (vacuum.into_expression.has_value()) {
    const Status expr_status =
        ReferenceExpression(*vacuum.into_expression, vacuum.span, std::nullopt);
    if (!expr_status.has_value()) {
      return expr_status;
    }
  }
  return {};
}

}  // namespace modern_sqlite::syntax_detail
