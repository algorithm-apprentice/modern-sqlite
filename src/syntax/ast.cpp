#include "modern_sqlite/syntax/ast.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ast_validator_internal.hpp"

namespace modern_sqlite::syntax_detail {

Status AstValidator::Validate(const Statement& statement) {
  if (source_size_ == 0U) {
    return std::unexpected(Error::Misuse("syntax tree source must not be empty"));
  }

  for (std::size_t index = 0; index < expressions_.size(); ++index) {
    const Status status = ValidateExpression(index);
    if (!status.has_value()) {
      return status;
    }
  }

  if (statement.valueless_by_exception()) {
    return std::unexpected(Error::Misuse("statement variant must contain a value"));
  }
  const Status statement_status = std::visit(
      Overloaded{
          [this](const SelectStatement& select) { return ValidateSelect(select); },
          [this](const CreateTableStatement& table) { return ValidateCreateTable(table); },
          [this](const CreateIndexStatement& index) { return ValidateCreateIndex(index); },
          [this](const CreateViewStatement& view) { return ValidateCreateView(view); },
          [this](const CreateTriggerStatement& trigger) { return ValidateCreateTrigger(trigger); },
          [this](const CreateVirtualTableStatement& vtab) {
            return ValidateCreateVirtualTable(vtab);
          },
          [this](const DropStatement& drop) { return ValidateDrop(drop); },
          [this](const ReindexStatement& reindex) { return ValidateReindex(reindex); },
          [this](const PragmaStatement& pragma) { return ValidatePragma(pragma); },
          [this](const AlterTableStatement& alter) { return ValidateAlterTable(alter); },
          [this](const AnalyzeStatement& analyze) { return ValidateAnalyze(analyze); },
          [this](const InsertStatement& insert) { return ValidateInsert(insert); },
          [this](const UpdateStatement& update) { return ValidateUpdate(update); },
          [this](const DeleteStatement& delete_statement) {
            return ValidateDelete(delete_statement);
          },
          [this](const BeginTransactionStatement& transaction) {
            return ValidateBegin(transaction);
          },
          [this](const CommitTransactionStatement& transaction) {
            return ValidateCommit(transaction);
          },
          [this](const RollbackTransactionStatement& transaction) {
            return ValidateTransaction(transaction.span);
          },
          [this](const SavepointStatement& savepoint) {
            return ValidateSavepoint(savepoint.span, savepoint.name);
          },
          [this](const ReleaseSavepointStatement& savepoint) {
            return ValidateSavepoint(savepoint.span, savepoint.name);
          },
          [this](const RollbackToSavepointStatement& savepoint) {
            return ValidateSavepoint(savepoint.span, savepoint.name);
          },
          [this](const AttachDatabaseStatement& attach) { return ValidateAttach(attach); },
          [this](const DetachDatabaseStatement& detach) { return ValidateDetach(detach); },
          [this](const VacuumStatement& vacuum) { return ValidateVacuum(vacuum); },
      },
      statement);
  if (!statement_status.has_value()) {
    return statement_status;
  }

  for (const std::uint8_t count : reference_counts_) {
    if (count != 1U) {
      return std::unexpected(Error::Misuse("every expression must have exactly one owner"));
    }
  }
  for (const std::uint8_t count : query_reference_counts_) {
    if (count != 1U) {
      return std::unexpected(Error::Misuse("every nested query must have exactly one owner"));
    }
  }
  return {};
}

Status AstValidator::ValidateRequiredSpan(SourceSpan span) const {
  if (span.empty()) {
    return std::unexpected(Error::Misuse("required syntax span must not be empty"));
  }
  if (span.end().value() > source_size_) {
    return std::unexpected(Error::Misuse("syntax span exceeds owned source"));
  }
  return {};
}

Status AstValidator::ValidateContainedSpan(SourceSpan span, SourceSpan owner) const {
  const Status status = ValidateRequiredSpan(span);
  if (!status.has_value()) {
    return status;
  }
  if (!Contains(owner, span)) {
    return std::unexpected(Error::Misuse("syntax span lies outside its owner"));
  }
  return {};
}

Status AstValidator::ValidateOptionalSpan(const std::optional<SourceSpan>& span,
                                          SourceSpan owner) const {
  if (!span.has_value()) {
    return {};
  }
  return ValidateContainedSpan(*span, owner);
}

Status AstValidator::ValidateRootSpan(SourceSpan span) const {
  const Status status = ValidateRequiredSpan(span);
  if (!status.has_value()) {
    return status;
  }
  if (span.begin().value() != 0U) {
    return std::unexpected(Error::Misuse("root statement span must begin at source offset zero"));
  }
  return {};
}

Status AstValidator::ValidateName(const QualifiedName& name, SourceSpan owner,
                                  std::size_t maximum_parts) const {
  const Status full_span_status = ValidateContainedSpan(name.span, owner);
  if (!full_span_status.has_value()) {
    return full_span_status;
  }
  if (name.parts.empty() || name.parts.size() > maximum_parts) {
    return std::unexpected(Error::Misuse("qualified name has an invalid part count"));
  }

  ByteOffset previous_end = name.span.begin();
  for (const SourceSpan part : name.parts) {
    const Status part_status = ValidateContainedSpan(part, name.span);
    if (!part_status.has_value()) {
      return part_status;
    }
    if (part.begin() < previous_end) {
      return std::unexpected(
          Error::Misuse("qualified name parts must be ordered and nonoverlapping"));
    }
    previous_end = part.end();
  }
  if (name.parts.front().begin() != name.span.begin() ||
      name.parts.back().end() != name.span.end()) {
    return std::unexpected(
        Error::Misuse("qualified name span must cover its first through last part"));
  }
  return {};
}

Status AstValidator::ReferenceExpression(ExpressionId id, SourceSpan owner,
                                         std::optional<std::size_t> parent) {
  if (id.value >= expressions_.size()) {
    return std::unexpected(Error::Misuse("expression reference is out of range"));
  }
  if ((parent.has_value() && id.value >= *parent) ||
      (query_parent_.has_value() && id.value >= *query_parent_)) {
    return std::unexpected(Error::Misuse("expression children must precede their parent"));
  }
  if (!Contains(owner, expressions_[id.value].span)) {
    return std::unexpected(Error::Misuse("referenced expression lies outside its owning syntax"));
  }
  if (reference_counts_[id.value] != 0U) {
    return std::unexpected(Error::Misuse("expression must not have multiple owners"));
  }
  reference_counts_[id.value] = 1U;
  return {};
}

Status AstValidator::ValidateWindowFrameBound(const WindowFrameBound& bound, SourceSpan owner,
                                              std::optional<std::size_t> parent) {
  if (!IsValid(bound.kind)) {
    return std::unexpected(Error::Misuse("window frame bound kind is invalid"));
  }
  const Status span_status = ValidateContainedSpan(bound.span, owner);
  if (!span_status.has_value()) {
    return span_status;
  }
  const bool needs_offset = bound.kind == WindowFrameBoundKind::Preceding ||
                            bound.kind == WindowFrameBoundKind::Following;
  if (needs_offset != bound.offset.has_value()) {
    return std::unexpected(
        Error::Misuse("window frame bound offset presence does not match its kind"));
  }
  if (bound.offset.has_value()) {
    return ReferenceExpression(*bound.offset, bound.span, parent);
  }
  return {};
}

Status AstValidator::ValidateWindowSpecification(const WindowSpecification& spec, SourceSpan owner,
                                                 std::optional<std::size_t> parent) {
  const Status span_status = ValidateContainedSpan(spec.span, owner);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (spec.bare_name) {
    if (!spec.base_name.has_value() || !spec.partition_by.empty() || !spec.order_by.empty() ||
        spec.frame.has_value()) {
      return std::unexpected(
          Error::Misuse("bare window name OVER clause must only specify a window name"));
    }
    return ValidateContainedSpan(*spec.base_name, spec.span);
  }
  ByteOffset previous_end = spec.span.begin();
  if (spec.base_name.has_value()) {
    const Status base_status = ValidateContainedSpan(*spec.base_name, spec.span);
    if (!base_status.has_value()) {
      return base_status;
    }
    previous_end = spec.base_name->end();
  }
  for (const ExpressionId partition : spec.partition_by) {
    const Status status = ReferenceExpression(partition, spec.span, parent);
    if (!status.has_value()) {
      return status;
    }
    const SourceSpan expr_span = expressions_[partition.value].span;
    if (expr_span.begin() < previous_end) {
      return std::unexpected(
          Error::Misuse("window PARTITION BY expressions must be in source order"));
    }
    previous_end = expr_span.end();
  }
  for (const OrderingTerm& term : spec.order_by) {
    const Status status = ValidateOrderingTerm(term, spec.span, parent);
    if (!status.has_value()) {
      return status;
    }
    if (term.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("window ORDER BY terms must be in source order"));
    }
    previous_end = term.span.end();
  }
  if (spec.frame.has_value()) {
    const WindowFrameSpec& frame = *spec.frame;
    if (!IsValid(frame.units) || !IsValid(frame.exclude)) {
      return std::unexpected(Error::Misuse("window frame units or exclude mode is invalid"));
    }
    const Status frame_span_status = ValidateContainedSpan(frame.span, spec.span);
    if (!frame_span_status.has_value()) {
      return frame_span_status;
    }
    if (frame.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("window frame must follow PARTITION BY and ORDER BY"));
    }
    const Status start_status = ValidateWindowFrameBound(frame.start, frame.span, parent);
    if (!start_status.has_value()) {
      return start_status;
    }
    const Status end_status = ValidateWindowFrameBound(frame.end, frame.span, parent);
    if (!end_status.has_value()) {
      return end_status;
    }
  }
  return {};
}

Status AstValidator::ValidateExpression(std::size_t index) {
  const Expression& expression = expressions_[index];
  const Status span_status = ValidateRequiredSpan(expression.span);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (expression.payload.valueless_by_exception()) {
    return std::unexpected(Error::Misuse("expression variant must contain a value"));
  }

  return std::visit(
      Overloaded{
          [this, &expression](const LiteralExpression& literal) -> Status {
            if (!IsValid(literal.kind)) {
              return std::unexpected(Error::Misuse("literal kind is invalid"));
            }
            const Status token_status = ValidateContainedSpan(literal.token, expression.span);
            if (!token_status.has_value()) {
              return token_status;
            }
            if (literal.token != expression.span) {
              return std::unexpected(
                  Error::Misuse("literal expression span must equal its token span"));
            }
            return Status{};
          },
          [this, &expression](const VariableExpression& variable) -> Status {
            const Status token_status = ValidateContainedSpan(variable.token, expression.span);
            if (!token_status.has_value()) {
              return token_status;
            }
            if (variable.token != expression.span) {
              return std::unexpected(
                  Error::Misuse("variable expression span must equal its token span"));
            }
            return Status{};
          },
          [this, &expression](const IdentifierExpression& identifier) -> Status {
            const Status name_status = ValidateName(identifier.name, expression.span, 3U);
            if (!name_status.has_value()) {
              return name_status;
            }
            if (identifier.name.span != expression.span) {
              return std::unexpected(
                  Error::Misuse("identifier expression span must equal its name span"));
            }
            return Status{};
          },
          [this, &expression](const WildcardExpression& wildcard) -> Status {
            const Status asterisk_status =
                ValidateContainedSpan(wildcard.asterisk, expression.span);
            if (!asterisk_status.has_value()) {
              return asterisk_status;
            }
            if (!wildcard.qualifier.has_value()) {
              if (wildcard.asterisk != expression.span) {
                return std::unexpected(
                    Error::Misuse("unqualified wildcard span must equal its asterisk span"));
              }
              return Status{};
            }
            const Status qualifier_status = ValidateName(*wildcard.qualifier, expression.span, 1U);
            if (!qualifier_status.has_value()) {
              return qualifier_status;
            }
            if (wildcard.qualifier->span.begin() != expression.span.begin() ||
                wildcard.qualifier->span.end() > wildcard.asterisk.begin() ||
                wildcard.asterisk.end() != expression.span.end()) {
              return std::unexpected(Error::Misuse("qualified wildcard spans are not ordered"));
            }
            return Status{};
          },
          [this, &expression, index](const UnaryExpression& unary) -> Status {
            if (!IsValid(unary.op)) {
              return std::unexpected(Error::Misuse("unary operator is invalid"));
            }
            const Status operator_status =
                ValidateContainedSpan(unary.operator_span, expression.span);
            if (!operator_status.has_value()) {
              return operator_status;
            }
            const Status operand_status =
                ReferenceExpression(unary.operand, expression.span, index);
            if (!operand_status.has_value()) {
              return operand_status;
            }
            const SourceSpan operand_span = expressions_[unary.operand.value].span;
            if (expression.span.begin() != unary.operator_span.begin() ||
                unary.operator_span.end() > operand_span.begin() ||
                operand_span.end() != expression.span.end()) {
              return std::unexpected(
                  Error::Misuse("unary expression span must exactly cover operator and operand"));
            }
            return Status{};
          },
          [this, &expression, index](const BinaryExpression& binary) -> Status {
            if (!IsValid(binary.op)) {
              return std::unexpected(Error::Misuse("binary operator is invalid"));
            }
            const Status operator_status =
                ValidateContainedSpan(binary.operator_span, expression.span);
            if (!operator_status.has_value()) {
              return operator_status;
            }
            const Status left_status = ReferenceExpression(binary.left, expression.span, index);
            if (!left_status.has_value()) {
              return left_status;
            }
            const Status right_status = ReferenceExpression(binary.right, expression.span, index);
            if (!right_status.has_value()) {
              return right_status;
            }
            const SourceSpan left_span = expressions_[binary.left.value].span;
            const SourceSpan right_span = expressions_[binary.right.value].span;
            if (expression.span.begin() != left_span.begin() ||
                left_span.end() > binary.operator_span.begin() ||
                binary.operator_span.end() > right_span.begin()) {
              return std::unexpected(
                  Error::Misuse("binary operands and operator must be in source order"));
            }
            if (binary.escape.has_value()) {
              if (binary.op != BinaryOperator::Like && binary.op != BinaryOperator::NotLike) {
                return std::unexpected(
                    Error::Misuse("ESCAPE clause is only valid for LIKE and NOT LIKE"));
              }
              const Status escape_status =
                  ReferenceExpression(*binary.escape, expression.span, index);
              if (!escape_status.has_value()) {
                return escape_status;
              }
              const SourceSpan escape_span = expressions_[binary.escape->value].span;
              if (right_span.end() > escape_span.begin() ||
                  escape_span.end() != expression.span.end()) {
                return std::unexpected(Error::Misuse(
                    "LIKE ESCAPE operand must follow pattern and end the expression"));
              }
            } else if (right_span.end() != expression.span.end()) {
              return std::unexpected(
                  Error::Misuse("binary expression span must exactly cover both operands"));
            }
            return Status{};
          },
          [this, &expression, index](const FunctionCallExpression& call) -> Status {
            const Status name_status = ValidateName(call.name, expression.span, 1U);
            if (!name_status.has_value()) {
              return name_status;
            }
            if (call.name.span.begin() != expression.span.begin()) {
              return std::unexpected(Error::Misuse("function expression must begin with its name"));
            }

            ByteOffset previous_end = call.name.span.end();
            for (const ExpressionId argument : call.arguments) {
              const Status argument_status = ReferenceExpression(argument, expression.span, index);
              if (!argument_status.has_value()) {
                return argument_status;
              }
              const SourceSpan argument_span = expressions_[argument.value].span;
              if (argument_span.begin() < previous_end) {
                return std::unexpected(Error::Misuse("function arguments must be in source order"));
              }
              previous_end = argument_span.end();
            }
            for (const OrderingTerm& term : call.order_by) {
              const Status term_status = ValidateOrderingTerm(term, expression.span, index);
              if (!term_status.has_value()) {
                return term_status;
              }
              if (term.span.begin() < previous_end) {
                return std::unexpected(
                    Error::Misuse("function ordering terms must follow arguments"));
              }
              previous_end = term.span.end();
            }
            if (call.filter.has_value()) {
              const Status filter_status =
                  ReferenceExpression(*call.filter, expression.span, index);
              if (!filter_status.has_value()) {
                return filter_status;
              }
              if (expressions_[call.filter->value].span.begin() < previous_end) {
                return std::unexpected(
                    Error::Misuse("function FILTER must follow arguments and ordering"));
              }
              previous_end = expressions_[call.filter->value].span.end();
            }
            if (call.over.has_value()) {
              const Status over_status =
                  ValidateWindowSpecification(*call.over, expression.span, index);
              if (!over_status.has_value()) {
                return over_status;
              }
              if (call.over->span.begin() < previous_end) {
                return std::unexpected(
                    Error::Misuse("function OVER must follow arguments, ordering, and FILTER"));
              }
            }
            return Status{};
          },
          [this, &expression, index](const CollateExpression& collate) -> Status {
            const Status keyword_status = ValidateContainedSpan(collate.keyword, expression.span);
            if (!keyword_status.has_value()) {
              return keyword_status;
            }
            const Status collation_status =
                ValidateContainedSpan(collate.collation, expression.span);
            if (!collation_status.has_value()) {
              return collation_status;
            }
            const Status operand_status =
                ReferenceExpression(collate.operand, expression.span, index);
            if (!operand_status.has_value()) {
              return operand_status;
            }
            const SourceSpan operand_span = expressions_[collate.operand.value].span;
            if (expression.span.begin() != operand_span.begin() ||
                operand_span.end() > collate.keyword.begin() ||
                collate.keyword.end() > collate.collation.begin() ||
                collate.collation.end() != expression.span.end()) {
              return std::unexpected(Error::Misuse("collation expression spans are not ordered"));
            }
            return Status{};
          },
          [this, &expression, index](const CastExpression& cast) -> Status {
            const Status as_status = ValidateContainedSpan(cast.as_keyword, expression.span);
            if (!as_status.has_value()) {
              return as_status;
            }
            const Status type_status = ValidateContainedSpan(cast.type_name, expression.span);
            if (!type_status.has_value()) {
              return type_status;
            }
            const Status operand_status = ReferenceExpression(cast.operand, expression.span, index);
            if (!operand_status.has_value()) {
              return operand_status;
            }
            const SourceSpan operand_span = expressions_[cast.operand.value].span;
            if (expression.span.begin() >= operand_span.begin() ||
                operand_span.end() > cast.as_keyword.begin() ||
                cast.as_keyword.end() > cast.type_name.begin() ||
                cast.type_name.end() >= expression.span.end()) {
              return std::unexpected(Error::Misuse("CAST expression spans are not ordered"));
            }
            return Status{};
          },
          [this, &expression, index](const NullTestExpression& null_test) -> Status {
            const Status op_status =
                ValidateContainedSpan(null_test.operator_span, expression.span);
            if (!op_status.has_value()) {
              return op_status;
            }
            const Status operand_status =
                ReferenceExpression(null_test.operand, expression.span, index);
            if (!operand_status.has_value()) {
              return operand_status;
            }
            const SourceSpan operand_span = expressions_[null_test.operand.value].span;
            if (expression.span.begin() != operand_span.begin() ||
                operand_span.end() > null_test.operator_span.begin() ||
                null_test.operator_span.end() != expression.span.end()) {
              return std::unexpected(Error::Misuse("null test expression spans are not ordered"));
            }
            return Status{};
          },
          [this, &expression, index](const BetweenExpression& between) -> Status {
            for (const SourceSpan span : {between.operator_span, between.and_span}) {
              if (const Status status = ValidateContainedSpan(span, expression.span);
                  !status.has_value()) {
                return status;
              }
            }
            for (const ExpressionId child : {between.operand, between.low, between.high}) {
              if (const Status status = ReferenceExpression(child, expression.span, index);
                  !status.has_value()) {
                return status;
              }
            }
            const SourceSpan operand_span = expressions_[between.operand.value].span;
            const SourceSpan low_span = expressions_[between.low.value].span;
            const SourceSpan high_span = expressions_[between.high.value].span;
            if (expression.span.begin() != operand_span.begin() ||
                operand_span.end() > between.operator_span.begin() ||
                between.operator_span.end() > low_span.begin() ||
                low_span.end() > between.and_span.begin() ||
                between.and_span.end() > high_span.begin() ||
                high_span.end() != expression.span.end()) {
              return std::unexpected(Error::Misuse("BETWEEN expression spans are not ordered"));
            }
            return Status{};
          },
          [this, &expression, index](const CaseExpression& case_expr) -> Status {
            if (case_expr.branches.empty()) {
              return std::unexpected(
                  Error::Misuse("CASE expression must have at least one WHEN branch"));
            }
            ByteOffset cursor = expression.span.begin();
            if (case_expr.base.has_value()) {
              if (const Status status =
                      ReferenceExpression(*case_expr.base, expression.span, index);
                  !status.has_value()) {
                return status;
              }
              const SourceSpan span = expressions_[case_expr.base->value].span;
              if (span.begin() <= cursor) {
                return std::unexpected(Error::Misuse("CASE base expression span is not ordered"));
              }
              cursor = span.end();
            }
            for (const CaseWhenClause& branch : case_expr.branches) {
              for (const ExpressionId child : {branch.when, branch.then}) {
                if (const Status status = ReferenceExpression(child, expression.span, index);
                    !status.has_value()) {
                  return status;
                }
                const SourceSpan span = expressions_[child.value].span;
                if (span.begin() < cursor) {
                  return std::unexpected(
                      Error::Misuse("CASE branch expression spans are not ordered"));
                }
                cursor = span.end();
              }
            }
            if (case_expr.else_expression.has_value()) {
              if (const Status status =
                      ReferenceExpression(*case_expr.else_expression, expression.span, index);
                  !status.has_value()) {
                return status;
              }
              const SourceSpan span = expressions_[case_expr.else_expression->value].span;
              if (span.begin() < cursor || span.end() >= expression.span.end()) {
                return std::unexpected(Error::Misuse("CASE ELSE expression span is not ordered"));
              }
            } else if (cursor >= expression.span.end()) {
              return std::unexpected(Error::Misuse("CASE expression must end with END"));
            }
            return Status{};
          },
          [this, &expression, index](const ParenthesizedExpression& parenthesized) -> Status {
            const Status child_status =
                ReferenceExpression(parenthesized.inner, expression.span, index);
            if (!child_status.has_value()) {
              return child_status;
            }
            const SourceSpan child_span = expressions_[parenthesized.inner.value].span;
            if (expression.span.begin() >= child_span.begin() ||
                expression.span.end() <= child_span.end()) {
              return std::unexpected(
                  Error::Misuse("parenthesized expression must strictly contain its child"));
            }
            return Status{};
          },
          [this, &expression, index](const InExpression& membership) -> Status {
            for (const SourceSpan span : {membership.operator_span, membership.list_span}) {
              const auto status = ValidateContainedSpan(span, expression.span);
              if (!status.has_value()) {
                return status;
              }
            }
            if (const auto status = ReferenceExpression(membership.operand, expression.span, index);
                !status.has_value()) {
              return status;
            }
            const auto operand_span = expressions_[membership.operand.value].span;
            if (std::holds_alternative<WildcardExpression>(
                    expressions_[membership.operand.value].payload) ||
                operand_span.begin() != expression.span.begin() ||
                operand_span.end() > membership.operator_span.begin() ||
                membership.operator_span.end() > membership.list_span.begin() ||
                membership.list_span.end() != expression.span.end()) {
              return std::unexpected(
                  Error::Misuse("IN operand, operator and list spans are not ordered"));
            }
            ByteOffset previous_end = membership.list_span.begin();
            for (const ExpressionId value : membership.values) {
              if (const auto status = ReferenceExpression(value, membership.list_span, index);
                  !status.has_value()) {
                return status;
              }
              const auto span = expressions_[value.value].span;
              const bool bare_table_subquery =
                  membership.values.size() == 1U &&
                  std::holds_alternative<SubqueryExpression>(expressions_[value.value].payload) &&
                  span.begin() == membership.list_span.begin() &&
                  span.end() == membership.list_span.end();
              if (!bare_table_subquery &&
                  (span.begin() < previous_end || span.begin() <= membership.list_span.begin() ||
                   span.end() >= membership.list_span.end())) {
                return std::unexpected(
                    Error::Misuse("IN list expressions must be ordered inside the list"));
              }
              previous_end = span.end();
            }
            const bool has_function =
                ExpressionHasLocalFunction(expressions_, membership.operand) ||
                std::ranges::any_of(membership.values, [this](ExpressionId value) {
                  return ExpressionHasLocalFunction(expressions_, value);
                });
            if (has_function != membership.has_local_function) {
              return std::unexpected(
                  Error::Misuse("IN local-function provenance does not match its operands"));
            }
            return Status{};
          },
          [this, &expression, index](const SubqueryExpression& subquery) -> Status {
            if ((subquery.kind != SubqueryKind::Scalar && subquery.kind != SubqueryKind::Exists &&
                 subquery.kind != SubqueryKind::Membership) ||
                subquery.query.value >= select_queries_.size()) {
              return std::unexpected(Error::Misuse("subquery reference or kind is invalid"));
            }
            if (query_reference_counts_[subquery.query.value] != 0U) {
              return std::unexpected(Error::Misuse("nested query must not have multiple owners"));
            }
            const SelectStatement& query = select_queries_[subquery.query.value];
            if (!Contains(expression.span, query.span) ||
                (subquery.kind != SubqueryKind::Membership &&
                 (expression.span.begin() >= query.span.begin() ||
                  expression.span.end() <= query.span.end()))) {
              return std::unexpected(
                  Error::Misuse("subquery expression must strictly contain its query"));
            }
            query_reference_counts_[subquery.query.value] = 1U;
            const auto previous = query_parent_;
            query_parent_ = index;
            ++nested_query_depth_;
            const Status status = ValidateSelect(query);
            --nested_query_depth_;
            query_parent_ = previous;
            return status;
          },
          [this, &expression, index](const RaiseExpression& raise) -> Status {
            if (!IsValid(raise.action)) {
              return std::unexpected(Error::Misuse("RAISE action is invalid"));
            }
            if (raise.action == RaiseAction::Ignore) {
              if (raise.message.has_value()) {
                return std::unexpected(Error::Misuse("RAISE(IGNORE) must not carry a message"));
              }
              return Status{};
            }
            if (!raise.message.has_value()) {
              return std::unexpected(
                  Error::Misuse("RAISE(ROLLBACK|ABORT|FAIL) requires a message expression"));
            }
            return ReferenceExpression(*raise.message, expression.span, index);
          },
      },
      expression.payload);
}

Status AstValidator::ValidateResultColumn(const ResultColumn& column, SourceSpan statement_span) {
  const Status span_status = ValidateContainedSpan(column.span, statement_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  const Status expression_status =
      ReferenceExpression(column.expression, column.span, std::nullopt);
  if (!expression_status.has_value()) {
    return expression_status;
  }
  const Status alias_status = ValidateOptionalSpan(column.alias, column.span);
  if (!alias_status.has_value()) {
    return alias_status;
  }
  if (column.alias.has_value() &&
      expressions_[column.expression.value].span.end() > column.alias->begin()) {
    return std::unexpected(Error::Misuse("result alias must follow its expression"));
  }
  return {};
}

Status AstValidator::ValidateIndexHint(const IndexHint& hint, SourceSpan owner,
                                       ByteOffset& previous_end) const {
  if (hint.kind == IndexHintKind::None) {
    if (!hint.span.empty() || hint.index_name.has_value()) {
      return std::unexpected(
          Error::Misuse("empty index hint must not specify a span or index name"));
    }
    return {};
  }
  const Status span_status = ValidateContainedSpan(hint.span, owner);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (hint.span.begin() < previous_end) {
    return std::unexpected(Error::Misuse("index hint must follow its table"));
  }
  if (hint.kind == IndexHintKind::NotIndexed) {
    if (hint.index_name.has_value()) {
      return std::unexpected(Error::Misuse("NOT INDEXED must not specify an index name"));
    }
  } else if (hint.kind == IndexHintKind::IndexedBy) {
    if (!hint.index_name.has_value()) {
      return std::unexpected(Error::Misuse("INDEXED BY requires an index name"));
    }
    const Status name_status = ValidateContainedSpan(*hint.index_name, hint.span);
    if (!name_status.has_value()) {
      return name_status;
    }
  } else {
    return std::unexpected(Error::Misuse("index hint kind is invalid"));
  }
  previous_end = hint.span.end();
  return {};
}

Status AstValidator::ValidateTableSource(const TableSource& source, SourceSpan statement_span) {
  const Status span_status = ValidateContainedSpan(source.span, statement_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  ByteOffset target_end{};
  if (const auto subquery = source.subquery; subquery.has_value()) {
    if (!source.name.parts.empty() || !source.name.span.empty() ||
        !source.subquery_span.has_value() || source.is_table_function ||
        source.function_span.has_value() || !source.function_arguments.empty()) {
      return std::unexpected(
          Error::Misuse("subquery table source must specify only a subquery and its span"));
    }
    const SourceSpan subquery_span = *source.subquery_span;
    const Status subquery_span_status = ValidateContainedSpan(subquery_span, source.span);
    if (!subquery_span_status.has_value()) {
      return subquery_span_status;
    }
    if (subquery->value >= select_queries_.size()) {
      return std::unexpected(Error::Misuse("subquery table source reference is out of range"));
    }
    if (query_reference_counts_[subquery->value] != 0U) {
      return std::unexpected(Error::Misuse("nested query must not have multiple owners"));
    }
    const SelectStatement& query = select_queries_[subquery->value];
    if (!Contains(subquery_span, query.span) || subquery_span.begin() >= query.span.begin() ||
        subquery_span.end() <= query.span.end()) {
      return std::unexpected(
          Error::Misuse("subquery table source span must strictly contain its query"));
    }
    query_reference_counts_[subquery->value] = 1U;
    ++nested_query_depth_;
    const Status query_status = ValidateSelect(query);
    --nested_query_depth_;
    if (!query_status.has_value()) {
      return query_status;
    }
    target_end = subquery_span.end();
  } else {
    if (source.subquery_span.has_value()) {
      return std::unexpected(Error::Misuse("named table source must not specify a subquery span"));
    }
    const Status name_status = ValidateName(source.name, source.span, 2U);
    if (!name_status.has_value()) {
      return name_status;
    }
    if (source.is_table_function) {
      if (!source.function_span.has_value()) {
        return std::unexpected(
            Error::Misuse("table-valued function source must specify a function span"));
      }
      const Status fn_span_status = ValidateContainedSpan(*source.function_span, source.span);
      if (!fn_span_status.has_value()) {
        return fn_span_status;
      }
      if (source.function_span->begin() != source.name.span.begin() ||
          source.function_span->end() <= source.name.span.end()) {
        return std::unexpected(
            Error::Misuse("table-valued function span must contain its name and argument list"));
      }
      for (const ExpressionId arg : source.function_arguments) {
        const Status arg_status = ReferenceExpression(arg, *source.function_span, std::nullopt);
        if (!arg_status.has_value()) {
          return arg_status;
        }
      }
      target_end = source.function_span->end();
    } else {
      if (source.function_span.has_value() || !source.function_arguments.empty()) {
        return std::unexpected(
            Error::Misuse("non-function table source must not specify function arguments"));
      }
      target_end = source.name.span.end();
    }
  }
  const Status alias_status = ValidateOptionalSpan(source.alias, source.span);
  if (!alias_status.has_value()) {
    return alias_status;
  }
  if (source.alias.has_value() && target_end > source.alias->begin()) {
    return std::unexpected(Error::Misuse("table alias must follow its source"));
  }
  ByteOffset after_alias = source.alias.has_value() ? source.alias->end() : target_end;
  const Status hint_status = ValidateIndexHint(source.index_hint, source.span, after_alias);
  if (!hint_status.has_value()) {
    return hint_status;
  }
  return {};
}

Status AstValidator::ValidateOrderingTerm(const OrderingTerm& term, SourceSpan owner,
                                          std::optional<std::size_t> maximum_index) {
  const Status span_status = ValidateContainedSpan(term.span, owner);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (!IsValid(term.order) || !IsValid(term.null_order)) {
    return std::unexpected(Error::Misuse("ordering term is invalid"));
  }
  return ReferenceExpression(term.expression, term.span, maximum_index);
}

Status AstValidator::ValidateLimit(const LimitClause& limit, SourceSpan statement_span) {
  const Status span_status = ValidateContainedSpan(limit.span, statement_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (!IsValid(limit.syntax)) {
    return std::unexpected(Error::Misuse("limit syntax is invalid"));
  }
  if ((limit.syntax == LimitSyntax::LimitOnly) != !limit.offset.has_value()) {
    return std::unexpected(Error::Misuse("limit syntax and offset presence disagree"));
  }

  const Status limit_status = ReferenceExpression(limit.limit, limit.span, std::nullopt);
  if (!limit_status.has_value()) {
    return limit_status;
  }
  if (limit.offset.has_value()) {
    const Status offset_status = ReferenceExpression(*limit.offset, limit.span, std::nullopt);
    if (!offset_status.has_value()) {
      return offset_status;
    }
    const SourceSpan limit_expression = expressions_[limit.limit.value].span;
    const SourceSpan offset_expression = expressions_[limit.offset->value].span;
    if (limit.syntax == LimitSyntax::OffsetKeyword &&
        limit_expression.end() > offset_expression.begin()) {
      return std::unexpected(Error::Misuse("OFFSET expression must follow the LIMIT expression"));
    }
    if (limit.syntax == LimitSyntax::Comma && offset_expression.end() > limit_expression.begin()) {
      return std::unexpected(Error::Misuse("comma LIMIT offset must precede the normalized limit"));
    }
  }
  return {};
}

Status AstValidator::ValidateSelectCore(const SelectCore& core, SourceSpan owner) {
  const Status span_status = ValidateContainedSpan(core.span, owner);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (!IsValid(core.quantifier)) {
    return std::unexpected(Error::Misuse("select quantifier is invalid"));
  }
  if (core.result_columns.empty()) {
    return std::unexpected(Error::Misuse("select core requires at least one result column"));
  }

  ByteOffset previous_end = core.span.begin();
  for (const ResultColumn& column : core.result_columns) {
    const Status column_status = ValidateResultColumn(column, core.span);
    if (!column_status.has_value()) {
      return column_status;
    }
    if (column.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("result columns must be in source order"));
    }
    previous_end = column.span.end();
  }
  ByteOffset clause_end = previous_end;
  const bool synthetic_select_all =
      core.result_columns.size() == 1U && !core.result_columns.front().alias.has_value() &&
      core.result_columns.front().span == core.span &&
      std::holds_alternative<WildcardExpression>(
          expressions_[core.result_columns.front().expression.value].payload) &&
      !std::get<WildcardExpression>(
           expressions_[core.result_columns.front().expression.value].payload)
           .qualifier.has_value();
  if (synthetic_select_all) {
    clause_end = core.span.begin();
  }
  if (core.from.size() > kMaximumSelectSources) {
    return std::unexpected(Error::Misuse("select source count exceeds the join limit"));
  }
  for (std::size_t index = 0; index < core.from.size(); ++index) {
    const TableSource& source = core.from[index];
    const Status source_status = ValidateTableSource(source, core.span);
    if (!source_status.has_value()) {
      return source_status;
    }
    if (source.span.begin() < clause_end) {
      return std::unexpected(Error::Misuse("select FROM clause is out of order"));
    }
    if (index == 0U) {
      if (source.join != SourceJoinKind::First || source.join_span.has_value() || source.natural) {
        return std::unexpected(Error::Misuse("first select source has a join operator"));
      }
    } else {
      if ((source.join != SourceJoinKind::Comma && source.join != SourceJoinKind::Cross &&
           source.join != SourceJoinKind::Inner && source.join != SourceJoinKind::Left &&
           source.join != SourceJoinKind::Right && source.join != SourceJoinKind::Full) ||
          !source.join_span.has_value()) {
        return std::unexpected(Error::Misuse("joined select source has an invalid operator"));
      }
      const Status joined_span = ValidateContainedSpan(*source.join_span, core.span);
      if (!joined_span.has_value()) {
        return joined_span;
      }
      if (source.join_span->empty() || source.join_span->begin() < clause_end ||
          source.join_span->end() > source.span.begin()) {
        return std::unexpected(Error::Misuse("select join operator is out of order"));
      }
    }
    clause_end = source.span.end();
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
        const Status column_status = ValidateContainedSpan(column, using_clause.span);
        if (!column_status.has_value()) {
          return column_status;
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
  if (core.where.has_value()) {
    const Status where_status = ReferenceExpression(*core.where, core.span, std::nullopt);
    if (!where_status.has_value()) {
      return where_status;
    }
    const SourceSpan where_span = expressions_[core.where->value].span;
    if (where_span.begin() < clause_end) {
      return std::unexpected(Error::Misuse("select WHERE clause is out of order"));
    }
    clause_end = where_span.end();
  }
  for (const ExpressionId expression : core.group_by) {
    const Status group_status = ReferenceExpression(expression, core.span, std::nullopt);
    if (!group_status.has_value()) {
      return group_status;
    }
    const SourceSpan group_span = expressions_[expression.value].span;
    if (group_span.begin() < clause_end) {
      return std::unexpected(Error::Misuse("select GROUP BY expressions are out of order"));
    }
    clause_end = group_span.end();
  }
  if (core.having.has_value()) {
    const Status having_status = ReferenceExpression(*core.having, core.span, std::nullopt);
    if (!having_status.has_value()) {
      return having_status;
    }
    const SourceSpan having_span = expressions_[core.having->value].span;
    if (having_span.begin() < clause_end) {
      return std::unexpected(Error::Misuse("select HAVING clause is out of order"));
    }
    clause_end = having_span.end();
  }
  for (const NamedWindowDefinition& window : core.windows) {
    const Status win_span = ValidateContainedSpan(window.span, core.span);
    if (!win_span.has_value()) {
      return win_span;
    }
    if (window.span.begin() < clause_end) {
      return std::unexpected(Error::Misuse("select WINDOW definitions are out of order"));
    }
    const Status name_status = ValidateContainedSpan(window.name, window.span);
    if (!name_status.has_value()) {
      return name_status;
    }
    const Status spec_status =
        ValidateWindowSpecification(window.specification, window.span, std::nullopt);
    if (!spec_status.has_value()) {
      return spec_status;
    }
    if (window.specification.bare_name || window.specification.span.begin() < window.name.end()) {
      return std::unexpected(Error::Misuse("select WINDOW definition specification is invalid"));
    }
    clause_end = window.span.end();
  }
  return {};
}

Status AstValidator::ValidateValuesCore(const ValuesCore& core, SourceSpan owner) {
  const Status span_status = ValidateContainedSpan(core.span, owner);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (core.rows.empty()) {
    return std::unexpected(Error::Misuse("VALUES core requires at least one row"));
  }
  ByteOffset previous_end = core.span.begin();
  for (const std::vector<ExpressionId>& row : core.rows) {
    if (row.empty()) {
      return std::unexpected(Error::Misuse("VALUES row requires at least one expression"));
    }
    for (const ExpressionId expression : row) {
      const Status expression_status = ReferenceExpression(expression, core.span, std::nullopt);
      if (!expression_status.has_value()) {
        return expression_status;
      }
      const SourceSpan expression_span = expressions_[expression.value].span;
      if (expression_span.begin() < previous_end) {
        return std::unexpected(Error::Misuse("VALUES expressions must be in source order"));
      }
      previous_end = expression_span.end();
    }
  }
  return {};
}

Status AstValidator::ValidateQueryCore(const QueryCore& core, SourceSpan owner) {
  return std::visit(
      [this, owner](const auto& value) -> Status {
        using Core = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Core, SelectCore>) {
          return ValidateSelectCore(value, owner);
        } else {
          return ValidateValuesCore(value, owner);
        }
      },
      core);
}

SourceSpan AstValidator::CoreSpan(const QueryCore& core) {
  return std::visit([](const auto& value) { return value.span; }, core);
}

bool AstValidator::IsValidMaterialization(CteMaterialization materialization) noexcept {
  switch (materialization) {
    case CteMaterialization::Default:
    case CteMaterialization::Materialized:
    case CteMaterialization::NotMaterialized:
      return true;
  }
  return false;
}

Status AstValidator::ValidateWithClause(const WithClause& with, SourceSpan statement_span) {
  const Status span_status = ValidateContainedSpan(with.span, statement_span);
  if (!span_status.has_value()) {
    return span_status;
  }
  if (with.expressions.empty()) {
    return std::unexpected(
        Error::Misuse("WITH clause must contain at least one common table expression"));
  }
  ByteOffset previous_end = with.span.begin();
  for (const CommonTableExpression& cte : with.expressions) {
    const Status cte_span_status = ValidateContainedSpan(cte.span, with.span);
    if (!cte_span_status.has_value()) {
      return cte_span_status;
    }
    if (cte.span.begin() < previous_end) {
      return std::unexpected(Error::Misuse("common table expressions must be in source order"));
    }
    const Status name_status = ValidateContainedSpan(cte.name, cte.span);
    if (!name_status.has_value()) {
      return name_status;
    }
    if (!IsValidMaterialization(cte.materialization)) {
      return std::unexpected(
          Error::Misuse("common table expression materialization hint is invalid"));
    }
    ByteOffset item_end = cte.name.end();
    for (const SourceSpan column : cte.columns) {
      const Status column_status = ValidateContainedSpan(column, cte.span);
      if (!column_status.has_value()) {
        return column_status;
      }
      if (column.begin() < item_end) {
        return std::unexpected(Error::Misuse("common table expression columns are out of order"));
      }
      item_end = column.end();
    }
    const Status query_span_status = ValidateContainedSpan(cte.query_span, cte.span);
    if (!query_span_status.has_value()) {
      return query_span_status;
    }
    if (cte.query_span.begin() < item_end || cte.query_span.end() != cte.span.end()) {
      return std::unexpected(Error::Misuse("common table expression query span is out of order"));
    }
    if (cte.query.value >= select_queries_.size()) {
      return std::unexpected(
          Error::Misuse("common table expression query reference is out of range"));
    }
    if (query_reference_counts_[cte.query.value] != 0U) {
      return std::unexpected(Error::Misuse("nested query must not have multiple owners"));
    }
    const SelectStatement& query = select_queries_[cte.query.value];
    if (!Contains(cte.query_span, query.span) || cte.query_span.begin() >= query.span.begin() ||
        cte.query_span.end() <= query.span.end()) {
      return std::unexpected(
          Error::Misuse("common table expression query span must strictly contain its query"));
    }
    query_reference_counts_[cte.query.value] = 1U;
    ++nested_query_depth_;
    const Status query_status = ValidateSelect(query);
    --nested_query_depth_;
    if (!query_status.has_value()) {
      return query_status;
    }
    previous_end = cte.span.end();
  }
  return {};
}

Status AstValidator::ValidateSelect(const SelectStatement& select) {
  const Status root_status =
      nested_query_depth_ != 0U ? ValidateRequiredSpan(select.span) : ValidateRootSpan(select.span);
  if (!root_status.has_value()) {
    return root_status;
  }
  if (select.with_clause.has_value()) {
    const SourceSpan with_span = select.with_clause->span;
    const Status with_status = ValidateWithClause(*select.with_clause, select.span);
    if (!with_status.has_value()) {
      return with_status;
    }
    if (CoreSpan(select.first).begin() < with_span.end()) {
      return std::unexpected(Error::Misuse("SELECT WITH clause must precede its first core"));
    }
  }
  const Status first_status = ValidateQueryCore(select.first, select.span);
  if (!first_status.has_value()) {
    return first_status;
  }

  ByteOffset clause_end = CoreSpan(select.first).end();
  for (const CompoundTerm& term : select.compounds) {
    if (!IsValid(term.operation) || !Contains(select.span, term.span) ||
        term.span.begin() < clause_end) {
      return std::unexpected(Error::Misuse("compound SELECT term is invalid or out of order"));
    }
    const Status core_status = ValidateQueryCore(term.core, term.span);
    if (!core_status.has_value()) {
      return core_status;
    }
    const SourceSpan core_span = CoreSpan(term.core);
    if (core_span.begin() < term.span.begin() || core_span.end() > term.span.end()) {
      return std::unexpected(Error::Misuse("compound SELECT core is outside its term"));
    }
    clause_end = term.span.end();
  }

  const QueryCore& rightmost =
      select.compounds.empty() ? select.first : select.compounds.back().core;
  if (std::holds_alternative<ValuesCore>(rightmost) &&
      (!select.order_by.empty() || select.limit.has_value())) {
    return std::unexpected(Error::Misuse("rightmost VALUES core cannot own ORDER BY or LIMIT"));
  }

  ByteOffset previous_order_end = clause_end;
  for (const OrderingTerm& term : select.order_by) {
    const Status term_status = ValidateOrderingTerm(term, select.span, std::nullopt);
    if (!term_status.has_value()) {
      return term_status;
    }
    if (term.span.begin() < previous_order_end) {
      return std::unexpected(Error::Misuse("select ORDER BY terms overlap or are out of order"));
    }
    previous_order_end = term.span.end();
    clause_end = term.span.end();
  }
  if (select.limit.has_value()) {
    if (select.limit->span.begin() < clause_end) {
      return std::unexpected(Error::Misuse("select LIMIT clause is out of order"));
    }
    return ValidateLimit(*select.limit, select.span);
  }
  return {};
}

}  // namespace modern_sqlite::syntax_detail

namespace modern_sqlite {

bool IsPatternOperation(BinaryOperator operation) noexcept {
  switch (operation) {
    case BinaryOperator::Like:
    case BinaryOperator::NotLike:
    case BinaryOperator::Glob:
    case BinaryOperator::NotGlob:
    case BinaryOperator::Regexp:
    case BinaryOperator::NotRegexp:
    case BinaryOperator::Match:
    case BinaryOperator::NotMatch:
      return true;
    default:
      return false;
  }
}

bool ExpressionHasLocalFunction(std::span<const Expression> expressions, ExpressionId id) {
  assert(id.value < expressions.size());
  return ExpressionHasLocalFunction(expressions[id.value], [&](ExpressionId child) {
    return ExpressionHasLocalFunction(expressions, child);
  });
}

namespace {
[[nodiscard]] std::uint8_t ComputeSyntaxExpressionFlags(
    std::span<const Expression> expressions) noexcept {
  std::uint8_t flags = 0U;
  for (const Expression& expression : expressions) {
    const auto* binary = std::get_if<BinaryExpression>(&expression.payload);
    if (std::holds_alternative<VariableExpression>(expression.payload)) {
      flags |= SyntaxTree::kExprFlagHasVariable;
    } else if (std::holds_alternative<SubqueryExpression>(expression.payload)) {
      flags |= SyntaxTree::kExprFlagHasSubquery;
      flags |= SyntaxTree::kExprFlagNeedsNormalization;
    } else if (const auto* fn = std::get_if<FunctionCallExpression>(&expression.payload);
               fn != nullptr) {
      flags |= SyntaxTree::kExprFlagHasFunctionCall;
      if (fn->arguments.size() > 8U || fn->filter.has_value() || !fn->order_by.empty() ||
          fn->over.has_value()) {
        flags |= SyntaxTree::kExprFlagNeedsNormalization;
      }
    } else if (std::holds_alternative<InExpression>(expression.payload) ||
               std::holds_alternative<CollateExpression>(expression.payload) ||
               (binary != nullptr &&
                (binary->op == BinaryOperator::And || binary->op == BinaryOperator::Is ||
                 binary->op == BinaryOperator::IsNot))) {
      flags |= SyntaxTree::kExprFlagNeedsNormalization;
    }
  }
  return flags;
}
}  // namespace

Result<SyntaxTree> SyntaxTree::Create(std::string source, std::vector<Expression> expressions,
                                      Statement statement,
                                      std::vector<SelectStatement> select_queries,
                                      ExplainMode explain_mode, ByteOffset source_offset) {
  syntax_detail::AstValidator validator{source.size(), std::span<const Expression>{expressions},
                                        select_queries};
  Status status = validator.Validate(statement);
  if (!status.has_value()) {
    return std::unexpected(std::move(status.error()));
  }
  const std::uint8_t expr_flags = ComputeSyntaxExpressionFlags(expressions);
  return SyntaxTree{std::move(source),
                    std::move(expressions),
                    std::move(statement),
                    std::move(select_queries),
                    explain_mode,
                    source_offset,
                    expr_flags};
}

Result<SyntaxTree> SyntaxTree::CreateFromParser(std::string source,
                                                std::vector<Expression> expressions,
                                                Statement statement,
                                                std::vector<SelectStatement> select_queries,
                                                ExplainMode explain_mode, ByteOffset source_offset,
                                                std::uint8_t expression_flags) {
#ifndef NDEBUG
  syntax_detail::AstValidator validator{source.size(), std::span<const Expression>{expressions},
                                        select_queries};
  Status status = validator.Validate(statement);
  if (!status.has_value()) {
    return std::unexpected(std::move(status.error()));
  }
#endif
  return SyntaxTree{std::move(source),         std::move(expressions), std::move(statement),
                    std::move(select_queries), explain_mode,           source_offset,
                    expression_flags};
}

void SyntaxTree::ReleaseStorageForReuse(RecycledStorage& storage) && noexcept {
  const auto retain_vec = [](auto& dst, auto& src, std::size_t max_cap) noexcept {
    if (!src.empty()) {
      src.clear();
    }
    if (src.capacity() > 0U && src.capacity() <= max_cap) {
      dst = std::move(src);
    } else if (dst.capacity() > max_cap) {
      std::remove_reference_t<decltype(dst)>{}.swap(dst);
    }
  };
  const auto push_slot = [](auto& slots, std::size_t& count, auto& src,
                            std::size_t max_cap) noexcept {
    if (count < slots.size() && src.capacity() > 0U && src.capacity() <= max_cap) {
      src.clear();
      slots[count++] = std::move(src);
    }
  };
  const auto harvest_select = [&](SelectStatement& select) noexcept {
    if (select.with_clause.has_value()) {
      retain_vec(storage.ctes_, select.with_clause->expressions, 8U);
    }
    if (auto* core = std::get_if<SelectCore>(&select.first); core != nullptr) {
      push_slot(storage.result_columns_, storage.result_columns_count_, core->result_columns, 32U);
      push_slot(storage.from_, storage.from_count_, core->from, 16U);
      push_slot(storage.expr_lists_, storage.expr_lists_count_, core->group_by, 16U);
    }
    retain_vec(storage.order_by_, select.order_by, 16U);
  };
  source_.clear();
  if (source_.capacity() > 0U && source_.capacity() <= 2048U) {
    storage.source_ = std::move(source_);
  } else if (storage.source_.capacity() > 2048U) {
    std::string{}.swap(storage.source_);
  }
  if ((expression_flags_ & kExprFlagHasFunctionCall) != 0U &&
      storage.expr_lists_count_ < RecycledStorage::kExprListSlots) {
    for (Expression& expr : expressions_) {
      if (storage.expr_lists_count_ >= RecycledStorage::kExprListSlots) {
        break;
      }
      if (auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
        push_slot(storage.expr_lists_, storage.expr_lists_count_, fn->arguments, 16U);
      }
    }
  }
  retain_vec(storage.expressions_, expressions_, 512U);
  if (auto* select = std::get_if<SelectStatement>(&statement_); select != nullptr) {
    harvest_select(*select);
  }
  for (SelectStatement& nested : select_queries_) {
    harvest_select(nested);
  }
  retain_vec(storage.select_queries_, select_queries_, 8U);
}

namespace syntax_detail {

void ForEachDirectExpressionChildErased(const Expression& expr, void* context,
                                        void (*visit)(void*, ExpressionId)) {
  switch (expr.payload.index()) {
    case ExprPayloadIndexOf<UnaryExpression>():
      visit(context, std::get_if<UnaryExpression>(&expr.payload)->operand);
      return;
    case ExprPayloadIndexOf<CollateExpression>():
      visit(context, std::get_if<CollateExpression>(&expr.payload)->operand);
      return;
    case ExprPayloadIndexOf<CastExpression>():
      visit(context, std::get_if<CastExpression>(&expr.payload)->operand);
      return;
    case ExprPayloadIndexOf<NullTestExpression>():
      visit(context, std::get_if<NullTestExpression>(&expr.payload)->operand);
      return;
    case ExprPayloadIndexOf<ParenthesizedExpression>():
      visit(context, std::get_if<ParenthesizedExpression>(&expr.payload)->inner);
      return;
    case ExprPayloadIndexOf<BinaryExpression>(): {
      const auto& payload = *std::get_if<BinaryExpression>(&expr.payload);
      visit(context, payload.left);
      visit(context, payload.right);
      if (payload.escape.has_value()) {
        visit(context, *payload.escape);
      }
      return;
    }
    case ExprPayloadIndexOf<BetweenExpression>(): {
      const auto& payload = *std::get_if<BetweenExpression>(&expr.payload);
      visit(context, payload.operand);
      visit(context, payload.low);
      visit(context, payload.high);
      return;
    }
    case ExprPayloadIndexOf<CaseExpression>(): {
      const auto& payload = *std::get_if<CaseExpression>(&expr.payload);
      if (payload.base.has_value()) {
        visit(context, *payload.base);
      }
      for (const CaseWhenClause& br : payload.branches) {
        visit(context, br.when);
        visit(context, br.then);
      }
      if (payload.else_expression.has_value()) {
        visit(context, *payload.else_expression);
      }
      return;
    }
    case ExprPayloadIndexOf<InExpression>(): {
      const auto& payload = *std::get_if<InExpression>(&expr.payload);
      visit(context, payload.operand);
      for (const ExpressionId v : payload.values) {
        visit(context, v);
      }
      return;
    }
    case ExprPayloadIndexOf<FunctionCallExpression>(): {
      const auto& payload = *std::get_if<FunctionCallExpression>(&expr.payload);
      for (const ExpressionId arg : payload.arguments) {
        visit(context, arg);
      }
      for (const OrderingTerm& ord : payload.order_by) {
        visit(context, ord.expression);
      }
      if (payload.filter.has_value()) {
        visit(context, *payload.filter);
      }
      return;
    }
    case ExprPayloadIndexOf<RaiseExpression>(): {
      const auto& payload = *std::get_if<RaiseExpression>(&expr.payload);
      if (payload.message.has_value()) {
        visit(context, *payload.message);
      }
      return;
    }
    default:
      return;
  }
}

}  // namespace syntax_detail

}  // namespace modern_sqlite
