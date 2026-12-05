#include "modern_sqlite/syntax/ast.hpp"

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

namespace modern_sqlite {
namespace {

template <class... Callables>
struct Overloaded : Callables... {
  using Callables::operator()...;
};

template <class... Callables>
Overloaded(Callables...) -> Overloaded<Callables...>;

[[nodiscard]] Status Misuse(std::string_view message) {
  return std::unexpected(Error::Create(ErrorCode::kMisuse, std::string{message}));
}

[[nodiscard]] constexpr bool Contains(SourceSpan outer, SourceSpan inner) noexcept {
  return outer.begin() <= inner.begin() && inner.end() <= outer.end();
}

[[nodiscard]] constexpr bool IsValid(LiteralKind value) noexcept {
  switch (value) {
    case LiteralKind::kNull:
    case LiteralKind::kInteger:
    case LiteralKind::kReal:
    case LiteralKind::kString:
    case LiteralKind::kBlob:
    case LiteralKind::kCurrentDate:
    case LiteralKind::kCurrentTime:
    case LiteralKind::kCurrentTimestamp:
    case LiteralKind::kTrue:
    case LiteralKind::kFalse:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(WindowFrameUnits value) noexcept {
  switch (value) {
    case WindowFrameUnits::kRange:
    case WindowFrameUnits::kRows:
    case WindowFrameUnits::kGroups:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(WindowFrameBoundKind value) noexcept {
  switch (value) {
    case WindowFrameBoundKind::kUnboundedPreceding:
    case WindowFrameBoundKind::kPreceding:
    case WindowFrameBoundKind::kCurrentRow:
    case WindowFrameBoundKind::kFollowing:
    case WindowFrameBoundKind::kUnboundedFollowing:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(WindowFrameExclude value) noexcept {
  switch (value) {
    case WindowFrameExclude::kNoOthers:
    case WindowFrameExclude::kCurrentRow:
    case WindowFrameExclude::kGroup:
    case WindowFrameExclude::kTies:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(UnaryOperator value) noexcept {
  switch (value) {
    case UnaryOperator::kPositive:
    case UnaryOperator::kNegative:
    case UnaryOperator::kBitwiseNot:
    case UnaryOperator::kNot:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(BinaryOperator value) noexcept {
  switch (value) {
    case BinaryOperator::kOr:
    case BinaryOperator::kAnd:
    case BinaryOperator::kLess:
    case BinaryOperator::kLessOrEqual:
    case BinaryOperator::kGreater:
    case BinaryOperator::kGreaterOrEqual:
    case BinaryOperator::kEqual:
    case BinaryOperator::kNotEqual:
    case BinaryOperator::kIs:
    case BinaryOperator::kIsNot:
    case BinaryOperator::kAdd:
    case BinaryOperator::kSubtract:
    case BinaryOperator::kMultiply:
    case BinaryOperator::kDivide:
    case BinaryOperator::kRemainder:
    case BinaryOperator::kLeftShift:
    case BinaryOperator::kRightShift:
    case BinaryOperator::kBitwiseAnd:
    case BinaryOperator::kBitwiseOr:
    case BinaryOperator::kConcatenate:
    case BinaryOperator::kJsonExtract:
    case BinaryOperator::kJsonExtractText:
    case BinaryOperator::kLike:
    case BinaryOperator::kNotLike:
    case BinaryOperator::kGlob:
    case BinaryOperator::kNotGlob:
    case BinaryOperator::kRegexp:
    case BinaryOperator::kNotRegexp:
    case BinaryOperator::kMatch:
    case BinaryOperator::kNotMatch:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(SelectQuantifier value) noexcept {
  switch (value) {
    case SelectQuantifier::kDefault:
    case SelectQuantifier::kAll:
    case SelectQuantifier::kDistinct:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(CompoundOperator value) noexcept {
  switch (value) {
    case CompoundOperator::kUnion:
    case CompoundOperator::kUnionAll:
    case CompoundOperator::kIntersect:
    case CompoundOperator::kExcept:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(SortOrder value) noexcept {
  switch (value) {
    case SortOrder::kDefault:
    case SortOrder::kAscending:
    case SortOrder::kDescending:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(NullOrder value) noexcept {
  switch (value) {
    case NullOrder::kDefault:
    case NullOrder::kFirst:
    case NullOrder::kLast:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(ConflictAction value) noexcept {
  switch (value) {
    case ConflictAction::kDefault:
    case ConflictAction::kRollback:
    case ConflictAction::kAbort:
    case ConflictAction::kFail:
    case ConflictAction::kIgnore:
    case ConflictAction::kReplace:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(ForeignKeyAction value) noexcept {
  switch (value) {
    case ForeignKeyAction::kNoAction:
    case ForeignKeyAction::kRestrict:
    case ForeignKeyAction::kSetNull:
    case ForeignKeyAction::kSetDefault:
    case ForeignKeyAction::kCascade:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(ForeignKeyDeferrable value) noexcept {
  switch (value) {
    case ForeignKeyDeferrable::kNone:
    case ForeignKeyDeferrable::kDeferrableInitiallyImmediate:
    case ForeignKeyDeferrable::kDeferrableInitiallyDeferred:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(LimitSyntax value) noexcept {
  switch (value) {
    case LimitSyntax::kLimitOnly:
    case LimitSyntax::kOffsetKeyword:
    case LimitSyntax::kComma:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(BeginTransactionMode value) noexcept {
  switch (value) {
    case BeginTransactionMode::kDeferred:
    case BeginTransactionMode::kImmediate:
    case BeginTransactionMode::kExclusive:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(CommitTransactionSyntax value) noexcept {
  switch (value) {
    case CommitTransactionSyntax::kCommit:
    case CommitTransactionSyntax::kEnd:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(RaiseAction value) noexcept {
  switch (value) {
    case RaiseAction::kIgnore:
    case RaiseAction::kRollback:
    case RaiseAction::kAbort:
    case RaiseAction::kFail:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(TriggerTiming value) noexcept {
  switch (value) {
    case TriggerTiming::kBefore:
    case TriggerTiming::kAfter:
    case TriggerTiming::kInsteadOf:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(TriggerEvent value) noexcept {
  switch (value) {
    case TriggerEvent::kInsert:
    case TriggerEvent::kDelete:
    case TriggerEvent::kUpdate:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(DropObjectKind value) noexcept {
  switch (value) {
    case DropObjectKind::kTable:
    case DropObjectKind::kIndex:
    case DropObjectKind::kView:
    case DropObjectKind::kTrigger:
      return true;
  }
  return false;
}

class Validator final {
 public:
  Validator(std::size_t source_size, std::span<const Expression> expressions,
            std::span<const SelectStatement> select_queries)
      : source_size_(source_size),
        expressions_(expressions),
        reference_counts_(expressions.size(), 0),
        select_queries_(select_queries),
        query_reference_counts_(select_queries.size(), 0) {}

  [[nodiscard]] Status Validate(const Statement& statement) {
    if (source_size_ == 0U) {
      return Misuse("syntax tree source must not be empty");
    }

    for (std::size_t index = 0; index < expressions_.size(); ++index) {
      const Status status = ValidateExpression(index);
      if (!status.has_value()) {
        return status;
      }
    }

    if (statement.valueless_by_exception()) {
      return Misuse("statement variant must contain a value");
    }
    const Status statement_status = std::visit(
        Overloaded{
            [this](const SelectStatement& select) { return ValidateSelect(select); },
            [this](const CreateTableStatement& table) { return ValidateCreateTable(table); },
            [this](const CreateIndexStatement& index) { return ValidateCreateIndex(index); },
            [this](const CreateViewStatement& view) { return ValidateCreateView(view); },
            [this](const CreateTriggerStatement& trigger) {
              return ValidateCreateTrigger(trigger);
            },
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
        },
        statement);
    if (!statement_status.has_value()) {
      return statement_status;
    }

    for (const std::uint8_t count : reference_counts_) {
      if (count != 1U) {
        return Misuse("every expression must have exactly one owner");
      }
    }
    for (const std::uint8_t count : query_reference_counts_) {
      if (count != 1U) {
        return Misuse("every nested query must have exactly one owner");
      }
    }
    return {};
  }

 private:
  [[nodiscard]] Status ValidateRequiredSpan(SourceSpan span) const {
    if (span.empty()) {
      return Misuse("required syntax span must not be empty");
    }
    if (span.end().value() > source_size_) {
      return Misuse("syntax span exceeds owned source");
    }
    return {};
  }

  [[nodiscard]] Status ValidateContainedSpan(SourceSpan span, SourceSpan owner) const {
    const Status status = ValidateRequiredSpan(span);
    if (!status.has_value()) {
      return status;
    }
    if (!Contains(owner, span)) {
      return Misuse("syntax span lies outside its owner");
    }
    return {};
  }

  [[nodiscard]] Status ValidateOptionalSpan(const std::optional<SourceSpan>& span,
                                            SourceSpan owner) const {
    if (!span.has_value()) {
      return {};
    }
    return ValidateContainedSpan(*span, owner);
  }

  [[nodiscard]] Status ValidateRootSpan(SourceSpan span) const {
    const Status status = ValidateRequiredSpan(span);
    if (!status.has_value()) {
      return status;
    }
    if (span.begin().value() != 0U) {
      return Misuse("root statement span must begin at source offset zero");
    }
    return {};
  }

  [[nodiscard]] Status ValidateName(const QualifiedName& name, SourceSpan owner,
                                    std::size_t maximum_parts) const {
    const Status full_span_status = ValidateContainedSpan(name.span, owner);
    if (!full_span_status.has_value()) {
      return full_span_status;
    }
    if (name.parts.empty() || name.parts.size() > maximum_parts) {
      return Misuse("qualified name has an invalid part count");
    }

    ByteOffset previous_end = name.span.begin();
    for (const SourceSpan part : name.parts) {
      const Status part_status = ValidateContainedSpan(part, name.span);
      if (!part_status.has_value()) {
        return part_status;
      }
      if (part.begin() < previous_end) {
        return Misuse("qualified name parts must be ordered and nonoverlapping");
      }
      previous_end = part.end();
    }
    if (name.parts.front().begin() != name.span.begin() ||
        name.parts.back().end() != name.span.end()) {
      return Misuse("qualified name span must cover its first through last part");
    }
    return {};
  }

  [[nodiscard]] Status ReferenceExpression(ExpressionId id, SourceSpan owner,
                                           std::optional<std::size_t> parent) {
    if (id.value >= expressions_.size()) {
      return Misuse("expression reference is out of range");
    }
    if ((parent.has_value() && id.value >= *parent) ||
        (query_parent_.has_value() && id.value >= *query_parent_)) {
      return Misuse("expression children must precede their parent");
    }
    if (!Contains(owner, expressions_[id.value].span)) {
      return Misuse("referenced expression lies outside its owning syntax");
    }
    if (reference_counts_[id.value] != 0U) {
      return Misuse("expression must not have multiple owners");
    }
    reference_counts_[id.value] = 1U;
    return {};
  }

  [[nodiscard]] Status ValidateWindowFrameBound(const WindowFrameBound& bound, SourceSpan owner,
                                                std::optional<std::size_t> parent) {
    if (!IsValid(bound.kind)) {
      return Misuse("window frame bound kind is invalid");
    }
    const Status span_status = ValidateContainedSpan(bound.span, owner);
    if (!span_status.has_value()) {
      return span_status;
    }
    const bool needs_offset = bound.kind == WindowFrameBoundKind::kPreceding ||
                              bound.kind == WindowFrameBoundKind::kFollowing;
    if (needs_offset != bound.offset.has_value()) {
      return Misuse("window frame bound offset presence does not match its kind");
    }
    if (bound.offset.has_value()) {
      return ReferenceExpression(*bound.offset, bound.span, parent);
    }
    return {};
  }

  [[nodiscard]] Status ValidateWindowSpecification(const WindowSpecification& spec,
                                                   SourceSpan owner,
                                                   std::optional<std::size_t> parent) {
    const Status span_status = ValidateContainedSpan(spec.span, owner);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (spec.bare_name) {
      if (!spec.base_name.has_value() || !spec.partition_by.empty() || !spec.order_by.empty() ||
          spec.frame.has_value()) {
        return Misuse("bare window name OVER clause must only specify a window name");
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
        return Misuse("window PARTITION BY expressions must be in source order");
      }
      previous_end = expr_span.end();
    }
    for (const OrderingTerm& term : spec.order_by) {
      const Status status = ValidateOrderingTerm(term, spec.span, parent);
      if (!status.has_value()) {
        return status;
      }
      if (term.span.begin() < previous_end) {
        return Misuse("window ORDER BY terms must be in source order");
      }
      previous_end = term.span.end();
    }
    if (spec.frame.has_value()) {
      const WindowFrameSpec& frame = *spec.frame;
      if (!IsValid(frame.units) || !IsValid(frame.exclude)) {
        return Misuse("window frame units or exclude mode is invalid");
      }
      const Status frame_span_status = ValidateContainedSpan(frame.span, spec.span);
      if (!frame_span_status.has_value()) {
        return frame_span_status;
      }
      if (frame.span.begin() < previous_end) {
        return Misuse("window frame must follow PARTITION BY and ORDER BY");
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

  [[nodiscard]] Status ValidateExpression(std::size_t index) {
    const Expression& expression = expressions_[index];
    const Status span_status = ValidateRequiredSpan(expression.span);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (expression.payload.valueless_by_exception()) {
      return Misuse("expression variant must contain a value");
    }

    return std::visit(
        Overloaded{
            [this, &expression](const LiteralExpression& literal) {
              if (!IsValid(literal.kind)) {
                return Misuse("literal kind is invalid");
              }
              const Status token_status = ValidateContainedSpan(literal.token, expression.span);
              if (!token_status.has_value()) {
                return token_status;
              }
              if (literal.token != expression.span) {
                return Misuse("literal expression span must equal its token span");
              }
              return Status{};
            },
            [this, &expression](const VariableExpression& variable) {
              const Status token_status = ValidateContainedSpan(variable.token, expression.span);
              if (!token_status.has_value()) {
                return token_status;
              }
              if (variable.token != expression.span) {
                return Misuse("variable expression span must equal its token span");
              }
              return Status{};
            },
            [this, &expression](const IdentifierExpression& identifier) {
              const Status name_status = ValidateName(identifier.name, expression.span, 3U);
              if (!name_status.has_value()) {
                return name_status;
              }
              if (identifier.name.span != expression.span) {
                return Misuse("identifier expression span must equal its name span");
              }
              return Status{};
            },
            [this, &expression](const WildcardExpression& wildcard) {
              const Status asterisk_status =
                  ValidateContainedSpan(wildcard.asterisk, expression.span);
              if (!asterisk_status.has_value()) {
                return asterisk_status;
              }
              if (!wildcard.qualifier.has_value()) {
                if (wildcard.asterisk != expression.span) {
                  return Misuse("unqualified wildcard span must equal its asterisk span");
                }
                return Status{};
              }
              const Status qualifier_status =
                  ValidateName(*wildcard.qualifier, expression.span, 1U);
              if (!qualifier_status.has_value()) {
                return qualifier_status;
              }
              if (wildcard.qualifier->span.begin() != expression.span.begin() ||
                  wildcard.qualifier->span.end() > wildcard.asterisk.begin() ||
                  wildcard.asterisk.end() != expression.span.end()) {
                return Misuse("qualified wildcard spans are not ordered");
              }
              return Status{};
            },
            [this, &expression, index](const UnaryExpression& unary) {
              if (!IsValid(unary.op)) {
                return Misuse("unary operator is invalid");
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
                return Misuse("unary expression span must exactly cover operator and operand");
              }
              return Status{};
            },
            [this, &expression, index](const BinaryExpression& binary) {
              if (!IsValid(binary.op)) {
                return Misuse("binary operator is invalid");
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
                return Misuse("binary operands and operator must be in source order");
              }
              if (right_span.end() != expression.span.end()) {
                return Misuse("binary expression span must exactly cover both operands");
              }
              return Status{};
            },
            [this, &expression, index](const FunctionCallExpression& call) {
              const Status name_status = ValidateName(call.name, expression.span, 1U);
              if (!name_status.has_value()) {
                return name_status;
              }
              if (call.name.span.begin() != expression.span.begin()) {
                return Misuse("function expression must begin with its name");
              }

              ByteOffset previous_end = call.name.span.end();
              for (const ExpressionId argument : call.arguments) {
                const Status argument_status =
                    ReferenceExpression(argument, expression.span, index);
                if (!argument_status.has_value()) {
                  return argument_status;
                }
                const SourceSpan argument_span = expressions_[argument.value].span;
                if (argument_span.begin() < previous_end) {
                  return Misuse("function arguments must be in source order");
                }
                previous_end = argument_span.end();
              }
              for (const OrderingTerm& term : call.order_by) {
                const Status term_status = ValidateOrderingTerm(term, expression.span, index);
                if (!term_status.has_value()) {
                  return term_status;
                }
                if (term.span.begin() < previous_end) {
                  return Misuse("function ordering terms must follow arguments");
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
                  return Misuse("function FILTER must follow arguments and ordering");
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
                  return Misuse("function OVER must follow arguments, ordering, and FILTER");
                }
              }
              return Status{};
            },
            [this, &expression, index](const CollateExpression& collate) {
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
                return Misuse("collation expression spans are not ordered");
              }
              return Status{};
            },
            [this, &expression, index](const CastExpression& cast) {
              const Status as_status = ValidateContainedSpan(cast.as_keyword, expression.span);
              if (!as_status.has_value()) {
                return as_status;
              }
              const Status type_status = ValidateContainedSpan(cast.type_name, expression.span);
              if (!type_status.has_value()) {
                return type_status;
              }
              const Status operand_status =
                  ReferenceExpression(cast.operand, expression.span, index);
              if (!operand_status.has_value()) {
                return operand_status;
              }
              const SourceSpan operand_span = expressions_[cast.operand.value].span;
              if (expression.span.begin() >= operand_span.begin() ||
                  operand_span.end() > cast.as_keyword.begin() ||
                  cast.as_keyword.end() > cast.type_name.begin() ||
                  cast.type_name.end() >= expression.span.end()) {
                return Misuse("CAST expression spans are not ordered");
              }
              return Status{};
            },
            [this, &expression, index](const NullTestExpression& null_test) {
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
                return Misuse("null test expression spans are not ordered");
              }
              return Status{};
            },
            [this, &expression, index](const BetweenExpression& between) {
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
                return Misuse("BETWEEN expression spans are not ordered");
              }
              return Status{};
            },
            [this, &expression, index](const CaseExpression& case_expr) {
              if (case_expr.branches.empty()) {
                return Misuse("CASE expression must have at least one WHEN branch");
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
                  return Misuse("CASE base expression span is not ordered");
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
                    return Misuse("CASE branch expression spans are not ordered");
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
                  return Misuse("CASE ELSE expression span is not ordered");
                }
              } else if (cursor >= expression.span.end()) {
                return Misuse("CASE expression must end with END");
              }
              return Status{};
            },
            [this, &expression, index](const ParenthesizedExpression& parenthesized) {
              const Status child_status =
                  ReferenceExpression(parenthesized.inner, expression.span, index);
              if (!child_status.has_value()) {
                return child_status;
              }
              const SourceSpan child_span = expressions_[parenthesized.inner.value].span;
              if (expression.span.begin() >= child_span.begin() ||
                  expression.span.end() <= child_span.end()) {
                return Misuse("parenthesized expression must strictly contain its child");
              }
              return Status{};
            },
            [this, &expression, index](const InExpression& membership) {
              for (const SourceSpan span : {membership.operator_span, membership.list_span}) {
                const auto status = ValidateContainedSpan(span, expression.span);
                if (!status.has_value()) {
                  return status;
                }
              }
              if (const auto status =
                      ReferenceExpression(membership.operand, expression.span, index);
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
                return Misuse("IN operand, operator and list spans are not ordered");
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
                  return Misuse("IN list expressions must be ordered inside the list");
                }
                previous_end = span.end();
              }
              const bool has_function =
                  ExpressionHasLocalFunction(expressions_, membership.operand) ||
                  std::ranges::any_of(membership.values, [this](ExpressionId value) {
                    return ExpressionHasLocalFunction(expressions_, value);
                  });
              if (has_function != membership.has_local_function) {
                return Misuse("IN local-function provenance does not match its operands");
              }
              return Status{};
            },
            [this, &expression, index](const SubqueryExpression& subquery) {
              if ((subquery.kind != SubqueryKind::kScalar &&
                   subquery.kind != SubqueryKind::kExists &&
                   subquery.kind != SubqueryKind::kMembership) ||
                  subquery.query.value >= select_queries_.size()) {
                return Misuse("subquery reference or kind is invalid");
              }
              if (query_reference_counts_[subquery.query.value] != 0U) {
                return Misuse("nested query must not have multiple owners");
              }
              const SelectStatement& query = select_queries_[subquery.query.value];
              if (!Contains(expression.span, query.span) ||
                  (subquery.kind != SubqueryKind::kMembership &&
                   (expression.span.begin() >= query.span.begin() ||
                    expression.span.end() <= query.span.end()))) {
                return Misuse("subquery expression must strictly contain its query");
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
            [this, &expression, index](const RaiseExpression& raise) {
              if (!IsValid(raise.action)) {
                return Misuse("RAISE action is invalid");
              }
              if (raise.action == RaiseAction::kIgnore) {
                if (raise.message.has_value()) {
                  return Misuse("RAISE(IGNORE) must not carry a message");
                }
                return Status{};
              }
              if (!raise.message.has_value()) {
                return Misuse("RAISE(ROLLBACK|ABORT|FAIL) requires a message expression");
              }
              return ReferenceExpression(*raise.message, expression.span, index);
            },
        },
        expression.payload);
  }

  [[nodiscard]] Status ValidateResultColumn(const ResultColumn& column, SourceSpan statement_span) {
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
      return Misuse("result alias must follow its expression");
    }
    return {};
  }

  [[nodiscard]] Status ValidateIndexHint(const IndexHint& hint, SourceSpan owner,
                                         ByteOffset& previous_end) const {
    if (hint.kind == IndexHintKind::kNone) {
      if (!hint.span.empty() || hint.index_name.has_value()) {
        return Misuse("empty index hint must not specify a span or index name");
      }
      return {};
    }
    const Status span_status = ValidateContainedSpan(hint.span, owner);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (hint.span.begin() < previous_end) {
      return Misuse("index hint must follow its table");
    }
    if (hint.kind == IndexHintKind::kNotIndexed) {
      if (hint.index_name.has_value()) {
        return Misuse("NOT INDEXED must not specify an index name");
      }
    } else if (hint.kind == IndexHintKind::kIndexedBy) {
      if (!hint.index_name.has_value()) {
        return Misuse("INDEXED BY requires an index name");
      }
      const Status name_status = ValidateContainedSpan(*hint.index_name, hint.span);
      if (!name_status.has_value()) {
        return name_status;
      }
    } else {
      return Misuse("index hint kind is invalid");
    }
    previous_end = hint.span.end();
    return {};
  }

  [[nodiscard]] Status ValidateTableSource(const TableSource& source, SourceSpan statement_span) {
    const Status span_status = ValidateContainedSpan(source.span, statement_span);
    if (!span_status.has_value()) {
      return span_status;
    }
    ByteOffset target_end{};
    if (const auto subquery = source.subquery; subquery.has_value()) {
      if (!source.name.parts.empty() || !source.name.span.empty() ||
          !source.subquery_span.has_value() || source.is_table_function ||
          source.function_span.has_value() || !source.function_arguments.empty()) {
        return Misuse("subquery table source must specify only a subquery and its span");
      }
      const SourceSpan subquery_span = *source.subquery_span;
      const Status subquery_span_status = ValidateContainedSpan(subquery_span, source.span);
      if (!subquery_span_status.has_value()) {
        return subquery_span_status;
      }
      if (subquery->value >= select_queries_.size()) {
        return Misuse("subquery table source reference is out of range");
      }
      if (query_reference_counts_[subquery->value] != 0U) {
        return Misuse("nested query must not have multiple owners");
      }
      const SelectStatement& query = select_queries_[subquery->value];
      if (!Contains(subquery_span, query.span) || subquery_span.begin() >= query.span.begin() ||
          subquery_span.end() <= query.span.end()) {
        return Misuse("subquery table source span must strictly contain its query");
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
        return Misuse("named table source must not specify a subquery span");
      }
      const Status name_status = ValidateName(source.name, source.span, 2U);
      if (!name_status.has_value()) {
        return name_status;
      }
      if (source.is_table_function) {
        if (!source.function_span.has_value()) {
          return Misuse("table-valued function source must specify a function span");
        }
        const Status fn_span_status = ValidateContainedSpan(*source.function_span, source.span);
        if (!fn_span_status.has_value()) {
          return fn_span_status;
        }
        if (source.function_span->begin() != source.name.span.begin() ||
            source.function_span->end() <= source.name.span.end()) {
          return Misuse("table-valued function span must contain its name and argument list");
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
          return Misuse("non-function table source must not specify function arguments");
        }
        target_end = source.name.span.end();
      }
    }
    const Status alias_status = ValidateOptionalSpan(source.alias, source.span);
    if (!alias_status.has_value()) {
      return alias_status;
    }
    if (source.alias.has_value() && target_end > source.alias->begin()) {
      return Misuse("table alias must follow its source");
    }
    ByteOffset after_alias = source.alias.has_value() ? source.alias->end() : target_end;
    const Status hint_status = ValidateIndexHint(source.index_hint, source.span, after_alias);
    if (!hint_status.has_value()) {
      return hint_status;
    }
    return {};
  }

  [[nodiscard]] Status ValidateOrderingTerm(const OrderingTerm& term, SourceSpan owner,
                                            std::optional<std::size_t> maximum_index) {
    const Status span_status = ValidateContainedSpan(term.span, owner);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (!IsValid(term.order) || !IsValid(term.null_order)) {
      return Misuse("ordering term is invalid");
    }
    return ReferenceExpression(term.expression, term.span, maximum_index);
  }

  [[nodiscard]] Status ValidateLimit(const LimitClause& limit, SourceSpan statement_span) {
    const Status span_status = ValidateContainedSpan(limit.span, statement_span);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (!IsValid(limit.syntax)) {
      return Misuse("limit syntax is invalid");
    }
    if ((limit.syntax == LimitSyntax::kLimitOnly) != !limit.offset.has_value()) {
      return Misuse("limit syntax and offset presence disagree");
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
      if (limit.syntax == LimitSyntax::kOffsetKeyword &&
          limit_expression.end() > offset_expression.begin()) {
        return Misuse("OFFSET expression must follow the LIMIT expression");
      }
      if (limit.syntax == LimitSyntax::kComma &&
          offset_expression.end() > limit_expression.begin()) {
        return Misuse("comma LIMIT offset must precede the normalized limit");
      }
    }
    return {};
  }

  [[nodiscard]] Status ValidateSelectCore(const SelectCore& core, SourceSpan owner) {
    const Status span_status = ValidateContainedSpan(core.span, owner);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (!IsValid(core.quantifier)) {
      return Misuse("select quantifier is invalid");
    }
    if (core.result_columns.empty()) {
      return Misuse("select core requires at least one result column");
    }

    ByteOffset previous_end = core.span.begin();
    for (const ResultColumn& column : core.result_columns) {
      const Status column_status = ValidateResultColumn(column, core.span);
      if (!column_status.has_value()) {
        return column_status;
      }
      if (column.span.begin() < previous_end) {
        return Misuse("result columns must be in source order");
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
      return Misuse("select source count exceeds the join limit");
    }
    for (std::size_t index = 0; index < core.from.size(); ++index) {
      const TableSource& source = core.from[index];
      const Status source_status = ValidateTableSource(source, core.span);
      if (!source_status.has_value()) {
        return source_status;
      }
      if (source.span.begin() < clause_end) {
        return Misuse("select FROM clause is out of order");
      }
      if (index == 0U) {
        if (source.join != SourceJoinKind::kFirst || source.join_span.has_value() ||
            source.natural) {
          return Misuse("first select source has a join operator");
        }
      } else {
        if ((source.join != SourceJoinKind::kComma && source.join != SourceJoinKind::kCross &&
             source.join != SourceJoinKind::kInner && source.join != SourceJoinKind::kLeft &&
             source.join != SourceJoinKind::kRight && source.join != SourceJoinKind::kFull) ||
            !source.join_span.has_value()) {
          return Misuse("joined select source has an invalid operator");
        }
        const Status joined_span = ValidateContainedSpan(*source.join_span, core.span);
        if (!joined_span.has_value()) {
          return joined_span;
        }
        if (source.join_span->empty() || source.join_span->begin() < clause_end ||
            source.join_span->end() > source.span.begin()) {
          return Misuse("select join operator is out of order");
        }
      }
      clause_end = source.span.end();
      if (source.using_clause.has_value()) {
        if (source.on.has_value()) {
          return Misuse("source cannot have both ON and USING clauses");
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
          return Misuse("source USING clause is empty or out of order");
        }
        ByteOffset column_end = using_clause.span.begin();
        for (const SourceSpan column : using_clause.columns) {
          const Status column_status = ValidateContainedSpan(column, using_clause.span);
          if (!column_status.has_value()) {
            return column_status;
          }
          if (column.empty() || column.begin() < column_end) {
            return Misuse("source USING columns are empty or out of order");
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
          return Misuse("source ON condition is out of order");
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
        return Misuse("select WHERE clause is out of order");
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
        return Misuse("select GROUP BY expressions are out of order");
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
        return Misuse("select HAVING clause is out of order");
      }
      clause_end = having_span.end();
    }
    for (const NamedWindowDefinition& window : core.windows) {
      const Status win_span = ValidateContainedSpan(window.span, core.span);
      if (!win_span.has_value()) {
        return win_span;
      }
      if (window.span.begin() < clause_end) {
        return Misuse("select WINDOW definitions are out of order");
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
        return Misuse("select WINDOW definition specification is invalid");
      }
      clause_end = window.span.end();
    }
    return {};
  }

  [[nodiscard]] Status ValidateValuesCore(const ValuesCore& core, SourceSpan owner) {
    const Status span_status = ValidateContainedSpan(core.span, owner);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (core.rows.empty()) {
      return Misuse("VALUES core requires at least one row");
    }
    ByteOffset previous_end = core.span.begin();
    for (const std::vector<ExpressionId>& row : core.rows) {
      if (row.empty()) {
        return Misuse("VALUES row requires at least one expression");
      }
      for (const ExpressionId expression : row) {
        const Status expression_status = ReferenceExpression(expression, core.span, std::nullopt);
        if (!expression_status.has_value()) {
          return expression_status;
        }
        const SourceSpan expression_span = expressions_[expression.value].span;
        if (expression_span.begin() < previous_end) {
          return Misuse("VALUES expressions must be in source order");
        }
        previous_end = expression_span.end();
      }
    }
    return {};
  }

  [[nodiscard]] Status ValidateQueryCore(const QueryCore& core, SourceSpan owner) {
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

  [[nodiscard]] static SourceSpan CoreSpan(const QueryCore& core) {
    return std::visit([](const auto& value) { return value.span; }, core);
  }

  [[nodiscard]] static bool IsValidMaterialization(CteMaterialization materialization) noexcept {
    switch (materialization) {
      case CteMaterialization::kDefault:
      case CteMaterialization::kMaterialized:
      case CteMaterialization::kNotMaterialized:
        return true;
    }
    return false;
  }

  [[nodiscard]] Status ValidateWithClause(const WithClause& with, SourceSpan statement_span) {
    const Status span_status = ValidateContainedSpan(with.span, statement_span);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (with.expressions.empty()) {
      return Misuse("WITH clause must contain at least one common table expression");
    }
    ByteOffset previous_end = with.span.begin();
    for (const CommonTableExpression& cte : with.expressions) {
      const Status cte_span_status = ValidateContainedSpan(cte.span, with.span);
      if (!cte_span_status.has_value()) {
        return cte_span_status;
      }
      if (cte.span.begin() < previous_end) {
        return Misuse("common table expressions must be in source order");
      }
      const Status name_status = ValidateContainedSpan(cte.name, cte.span);
      if (!name_status.has_value()) {
        return name_status;
      }
      if (!IsValidMaterialization(cte.materialization)) {
        return Misuse("common table expression materialization hint is invalid");
      }
      ByteOffset item_end = cte.name.end();
      for (const SourceSpan column : cte.columns) {
        const Status column_status = ValidateContainedSpan(column, cte.span);
        if (!column_status.has_value()) {
          return column_status;
        }
        if (column.begin() < item_end) {
          return Misuse("common table expression columns are out of order");
        }
        item_end = column.end();
      }
      const Status query_span_status = ValidateContainedSpan(cte.query_span, cte.span);
      if (!query_span_status.has_value()) {
        return query_span_status;
      }
      if (cte.query_span.begin() < item_end || cte.query_span.end() != cte.span.end()) {
        return Misuse("common table expression query span is out of order");
      }
      if (cte.query.value >= select_queries_.size()) {
        return Misuse("common table expression query reference is out of range");
      }
      if (query_reference_counts_[cte.query.value] != 0U) {
        return Misuse("nested query must not have multiple owners");
      }
      const SelectStatement& query = select_queries_[cte.query.value];
      if (!Contains(cte.query_span, query.span) || cte.query_span.begin() >= query.span.begin() ||
          cte.query_span.end() <= query.span.end()) {
        return Misuse("common table expression query span must strictly contain its query");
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

  [[nodiscard]] Status ValidateSelect(const SelectStatement& select) {
    const Status root_status = nested_query_depth_ != 0U ? ValidateRequiredSpan(select.span)
                                                         : ValidateRootSpan(select.span);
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
        return Misuse("SELECT WITH clause must precede its first core");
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
        return Misuse("compound SELECT term is invalid or out of order");
      }
      const Status core_status = ValidateQueryCore(term.core, term.span);
      if (!core_status.has_value()) {
        return core_status;
      }
      const SourceSpan core_span = CoreSpan(term.core);
      if (core_span.begin() < term.span.begin() || core_span.end() > term.span.end()) {
        return Misuse("compound SELECT core is outside its term");
      }
      clause_end = term.span.end();
    }

    const QueryCore& rightmost =
        select.compounds.empty() ? select.first : select.compounds.back().core;
    if (std::holds_alternative<ValuesCore>(rightmost) &&
        (!select.order_by.empty() || select.limit.has_value())) {
      return Misuse("rightmost VALUES core cannot own ORDER BY or LIMIT");
    }

    ByteOffset previous_order_end = clause_end;
    for (const OrderingTerm& term : select.order_by) {
      const Status term_status = ValidateOrderingTerm(term, select.span, std::nullopt);
      if (!term_status.has_value()) {
        return term_status;
      }
      if (term.span.begin() < previous_order_end) {
        return Misuse("select ORDER BY terms overlap or are out of order");
      }
      previous_order_end = term.span.end();
      clause_end = term.span.end();
    }
    if (select.limit.has_value()) {
      if (select.limit->span.begin() < clause_end) {
        return Misuse("select LIMIT clause is out of order");
      }
      return ValidateLimit(*select.limit, select.span);
    }
    return {};
  }

  [[nodiscard]] Status ValidateIndexedTerm(const IndexedTerm& term, SourceSpan owner) {
    const Status span_status = ValidateContainedSpan(term.span, owner);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (!IsValid(term.order)) {
      return Misuse("indexed term sort order is invalid");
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
      return Misuse("indexed term collation must follow its expression");
    }
    return {};
  }

  [[nodiscard]] Status ValidateIndexedTerms(std::span<const IndexedTerm> terms, SourceSpan owner) {
    if (terms.empty()) {
      return Misuse("key or index requires at least one indexed term");
    }
    ByteOffset previous_end = owner.begin();
    for (const IndexedTerm& term : terms) {
      const Status term_status = ValidateIndexedTerm(term, owner);
      if (!term_status.has_value()) {
        return term_status;
      }
      if (term.span.begin() < previous_end) {
        return Misuse("indexed terms must be in source order");
      }
      previous_end = term.span.end();
    }
    return {};
  }

  [[nodiscard]] Status ValidateForeignKeyClause(const ForeignKeyClause& clause,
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
      return Misuse("foreign-key clause attributes are invalid");
    }
    ByteOffset previous_end = clause.parent_table.end();
    for (const SourceSpan col : clause.parent_columns) {
      const Status col_status = ValidateContainedSpan(col, clause.span);
      if (!col_status.has_value()) {
        return col_status;
      }
      if (col.begin() < previous_end) {
        return Misuse("foreign-key parent columns must be in source order");
      }
      previous_end = col.end();
    }
    return {};
  }

  [[nodiscard]] Status ValidateColumnConstraint(const ColumnConstraint& constraint,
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
      return Misuse("column constraint variant must contain a value");
    }

    return std::visit(
        Overloaded{
            [](const PrimaryKeyColumnConstraint& primary_key) {
              if (!IsValid(primary_key.order) || !IsValid(primary_key.conflict)) {
                return Misuse("primary-key column constraint is invalid");
              }
              return Status{};
            },
            [](const NullColumnConstraint& null_value) {
              if (!IsValid(null_value.conflict)) {
                return Misuse("null conflict action is invalid");
              }
              return Status{};
            },
            [](const NotNullColumnConstraint& not_null) {
              if (!IsValid(not_null.conflict)) {
                return Misuse("not-null conflict action is invalid");
              }
              return Status{};
            },
            [](const UniqueColumnConstraint& unique) {
              if (!IsValid(unique.conflict)) {
                return Misuse("unique conflict action is invalid");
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
            [](const DeferrableColumnConstraint& deferrable) {
              if (!IsValid(deferrable.deferrable)) {
                return Misuse("deferrable column constraint is invalid");
              }
              return Status{};
            },
            [this, &constraint](const GeneratedColumnConstraint& generated) {
              if (generated.storage != GeneratedColumnStorage::kVirtual &&
                  generated.storage != GeneratedColumnStorage::kStored) {
                return Misuse("generated column storage mode is invalid");
              }
              return ReferenceExpression(generated.expression, constraint.span, std::nullopt);
            },
        },
        constraint.payload);
  }

  [[nodiscard]] Status ValidateColumn(const ColumnDefinition& column, SourceSpan statement_span) {
    const Status span_status = ValidateContainedSpan(column.span, statement_span);
    if (!span_status.has_value()) {
      return span_status;
    }
    const Status name_status = ValidateContainedSpan(column.name, column.span);
    if (!name_status.has_value()) {
      return name_status;
    }
    if (column.name.begin() != column.span.begin()) {
      return Misuse("column definition must begin with its name");
    }
    const Status type_status = ValidateOptionalSpan(column.type_name, column.span);
    if (!type_status.has_value()) {
      return type_status;
    }
    if (column.type_name.has_value() && column.name.end() > column.type_name->begin()) {
      return Misuse("column type must follow the column name");
    }

    ByteOffset previous_end =
        column.type_name.has_value() ? column.type_name->end() : column.name.end();
    for (const ColumnConstraint& constraint : column.constraints) {
      const Status constraint_status = ValidateColumnConstraint(constraint, column.span);
      if (!constraint_status.has_value()) {
        return constraint_status;
      }
      if (constraint.span.begin() < previous_end) {
        return Misuse("column constraints must be in source order");
      }
      previous_end = constraint.span.end();
    }
    if (previous_end != column.span.end()) {
      return Misuse("column definition span must end with its final component");
    }
    return {};
  }

  [[nodiscard]] Status ValidateTableConstraint(const TableConstraint& constraint,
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
      return Misuse("table constraint variant must contain a value");
    }

    return std::visit(
        Overloaded{
            [this, &constraint](const PrimaryKeyTableConstraint& primary_key) {
              if (!IsValid(primary_key.conflict)) {
                return Misuse("primary-key conflict action is invalid");
              }
              return ValidateIndexedTerms(primary_key.terms, constraint.span);
            },
            [this, &constraint](const UniqueTableConstraint& unique) {
              if (!IsValid(unique.conflict)) {
                return Misuse("unique conflict action is invalid");
              }
              return ValidateIndexedTerms(unique.terms, constraint.span);
            },
            [this, &constraint](const CheckTableConstraint& check) {
              return ReferenceExpression(check.expression, constraint.span, std::nullopt);
            },
            [this, &constraint](const ForeignKeyTableConstraint& fk) {
              if (fk.columns.empty()) {
                return Misuse("foreign-key constraint requires at least one column");
              }
              ByteOffset prev = constraint.span.begin();
              for (const SourceSpan col : fk.columns) {
                const Status col_status = ValidateContainedSpan(col, constraint.span);
                if (!col_status.has_value()) {
                  return col_status;
                }
                if (col.begin() < prev) {
                  return Misuse("foreign-key columns must be in source order");
                }
                prev = col.end();
              }
              if (fk.clause.span.begin() < prev) {
                return Misuse("foreign-key REFERENCES clause must follow child columns");
              }
              return ValidateForeignKeyClause(fk.clause, constraint.span);
            },
        },
        constraint.payload);
  }

  [[nodiscard]] Status ValidateCreateTable(const CreateTableStatement& table) {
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
        return Misuse("CREATE TABLE AS SELECT cannot include columns, constraints, or options");
      }
      if (table.as_query->value >= select_queries_.size()) {
        return Misuse("CREATE TABLE AS SELECT query reference is out of range");
      }
      if (query_reference_counts_[table.as_query->value] != 0U) {
        return Misuse("nested query must not have multiple owners");
      }
      const SelectStatement& query = select_queries_[table.as_query->value];
      if (!Contains(table.span, query.span) || query.span.begin() < table.name.span.end() ||
          query.span.end() != table.span.end()) {
        return Misuse("CREATE TABLE AS SELECT query must follow table name and end the statement");
      }
      query_reference_counts_[table.as_query->value] = 1U;
      ++nested_query_depth_;
      const Status status = ValidateSelect(query);
      --nested_query_depth_;
      return status;
    }
    if (table.columns.empty()) {
      return Misuse("create-table statement requires at least one column");
    }

    ByteOffset previous_end = table.name.span.end();
    for (const ColumnDefinition& column : table.columns) {
      const Status column_status = ValidateColumn(column, table.span);
      if (!column_status.has_value()) {
        return column_status;
      }
      if (column.span.begin() < previous_end) {
        return Misuse("table columns must be in source order");
      }
      previous_end = column.span.end();
    }
    for (const TableConstraint& constraint : table.constraints) {
      const Status constraint_status = ValidateTableConstraint(constraint, table.span);
      if (!constraint_status.has_value()) {
        return constraint_status;
      }
      if (constraint.span.begin() < previous_end) {
        return Misuse("table constraints must follow columns in source order");
      }
      previous_end = constraint.span.end();
    }
    return {};
  }

  [[nodiscard]] Status ValidateCreateIndex(const CreateIndexStatement& index) {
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

  [[nodiscard]] Status ValidateCreateView(const CreateViewStatement& view) {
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
        return Misuse("CREATE VIEW columns must be in source order");
      }
      previous_end = column.end();
    }
    if (view.query.value >= select_queries_.size()) {
      return Misuse("CREATE VIEW query reference is out of range");
    }
    if (query_reference_counts_[view.query.value] != 0U) {
      return Misuse("nested query must not have multiple owners");
    }
    const SelectStatement& query = select_queries_[view.query.value];
    if (!Contains(view.span, query.span) || query.span.begin() < previous_end ||
        query.span.end() != view.span.end()) {
      return Misuse("CREATE VIEW query must follow header and end the statement");
    }
    query_reference_counts_[view.query.value] = 1U;
    ++nested_query_depth_;
    const Status status = ValidateSelect(query);
    --nested_query_depth_;
    return status;
  }

  [[nodiscard]] Status ValidateCreateVirtualTable(const CreateVirtualTableStatement& vtab) {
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
      return Misuse("CREATE VIRTUAL TABLE module name must follow table name");
    }
    ByteOffset previous_end = vtab.module_name.end();
    for (const SourceSpan arg : vtab.module_arguments) {
      if (!arg.empty()) {
        const Status arg_status = ValidateContainedSpan(arg, vtab.span);
        if (!arg_status.has_value()) {
          return arg_status;
        }
        if (arg.begin() < previous_end) {
          return Misuse("CREATE VIRTUAL TABLE arguments must be in source order");
        }
        previous_end = arg.end();
      }
    }
    return {};
  }

  [[nodiscard]] Status ValidateCreateTrigger(const CreateTriggerStatement& trigger) {
    const Status root_status = ValidateRootSpan(trigger.span);
    if (!root_status.has_value()) {
      return root_status;
    }
    if (!IsValid(trigger.timing) || !IsValid(trigger.event)) {
      return Misuse("CREATE TRIGGER timing or event is invalid");
    }
    const Status name_status = ValidateName(trigger.name, trigger.span, 2U);
    if (!name_status.has_value()) {
      return name_status;
    }
    ByteOffset previous_end = trigger.name.span.end();
    if (!trigger.update_columns.empty() && trigger.event != TriggerEvent::kUpdate) {
      return Misuse("CREATE TRIGGER UPDATE OF columns require an UPDATE event");
    }
    for (const SourceSpan column : trigger.update_columns) {
      const Status column_status = ValidateContainedSpan(column, trigger.span);
      if (!column_status.has_value()) {
        return column_status;
      }
      if (column.begin() < previous_end) {
        return Misuse("CREATE TRIGGER UPDATE OF columns must be in source order");
      }
      previous_end = column.end();
    }
    const Status target_status = ValidateName(trigger.target, trigger.span, 1U);
    if (!target_status.has_value()) {
      return target_status;
    }
    if (trigger.target.span.begin() < previous_end) {
      return Misuse("CREATE TRIGGER target table is out of order");
    }
    previous_end = trigger.target.span.end();
    if (trigger.when.has_value()) {
      const Status when_status = ReferenceExpression(*trigger.when, trigger.span, std::nullopt);
      if (!when_status.has_value()) {
        return when_status;
      }
      const SourceSpan when_span = expressions_[trigger.when->value].span;
      if (when_span.begin() < previous_end) {
        return Misuse("CREATE TRIGGER WHEN expression is out of order");
      }
      previous_end = when_span.end();
    }
    if (trigger.body.empty()) {
      return Misuse("CREATE TRIGGER requires at least one body statement");
    }
    for (const TriggerBodyStatement& body_stmt : trigger.body) {
      const Status body_status = std::visit(
          Overloaded{
              [&](SelectQueryId query_id) -> Status {
                if (query_id.value >= select_queries_.size()) {
                  return Misuse("trigger body SELECT query reference is out of range");
                }
                if (query_reference_counts_[query_id.value] != 0U) {
                  return Misuse("nested query must not have multiple owners");
                }
                const SelectStatement& query = select_queries_[query_id.value];
                if (!Contains(trigger.span, query.span) || query.span.begin() < previous_end) {
                  return Misuse("trigger body SELECT statement is out of order");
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
                  return Misuse("trigger body INSERT statement is out of order");
                }
                const Status status = ValidateInsert(insert, false);
                previous_end = insert.span.end();
                return status;
              },
              [&](const UpdateStatement& update) -> Status {
                if (!Contains(trigger.span, update.span) || update.span.begin() < previous_end) {
                  return Misuse("trigger body UPDATE statement is out of order");
                }
                const Status status = ValidateUpdate(update, false);
                previous_end = update.span.end();
                return status;
              },
              [&](const DeleteStatement& del) -> Status {
                if (!Contains(trigger.span, del.span) || del.span.begin() < previous_end) {
                  return Misuse("trigger body DELETE statement is out of order");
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

  [[nodiscard]] Status ValidateDrop(const DropStatement& drop) const {
    const Status root_status = ValidateRootSpan(drop.span);
    if (!root_status.has_value()) {
      return root_status;
    }
    if (!IsValid(drop.kind)) {
      return Misuse("DROP object kind is invalid");
    }
    const Status name_status = ValidateName(drop.name, drop.span, 2U);
    if (!name_status.has_value()) {
      return name_status;
    }
    if (drop.name.span.end() != drop.span.end()) {
      return Misuse("DROP target name must end the statement");
    }
    return {};
  }

  [[nodiscard]] Status ValidateReindex(const ReindexStatement& reindex) const {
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
        return Misuse("REINDEX target name must end the statement");
      }
    }
    return {};
  }

  [[nodiscard]] Status ValidatePragma(const PragmaStatement& pragma) const {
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
        return Misuse("PRAGMA with value flag requires a value span");
      }
      const Status val_status = ValidateContainedSpan(*pragma.value, pragma.span);
      if (!val_status.has_value()) {
        return val_status;
      }
      if (pragma.value->begin() < pragma.name.span.end()) {
        return Misuse("PRAGMA value must follow pragma name");
      }
      return {};
    }
    if (pragma.value.has_value()) {
      return Misuse("PRAGMA without value flag must not carry a value span");
    }
    if (pragma.name.span.end() != pragma.span.end()) {
      return Misuse("PRAGMA name must end a value-free PRAGMA statement");
    }
    return {};
  }

  [[nodiscard]] Status ValidateAlterTable(const AlterTableStatement& alter) {
    const Status root_status = ValidateRootSpan(alter.span);
    if (!root_status.has_value()) {
      return root_status;
    }
    const Status table_status = ValidateName(alter.table, alter.span, 2U);
    if (!table_status.has_value()) {
      return table_status;
    }
    if (alter.action.valueless_by_exception()) {
      return Misuse("ALTER TABLE action must contain a value");
    }
    return std::visit(
        Overloaded{
            [&](const AlterTableRenameTable& rename) -> Status {
              const Status name_status = ValidateContainedSpan(rename.new_name, alter.span);
              if (!name_status.has_value()) {
                return name_status;
              }
              if (rename.new_name.begin() < alter.table.span.end()) {
                return Misuse("ALTER TABLE RENAME TO name must follow table name");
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
                return Misuse("ALTER TABLE RENAME COLUMN spans must be in source order");
              }
              return {};
            },
            [&](const AlterTableAddColumn& add) -> Status {
              const Status col_status = ValidateColumn(add.column, alter.span);
              if (!col_status.has_value()) {
                return col_status;
              }
              if (add.column.span.begin() < alter.table.span.end()) {
                return Misuse("ALTER TABLE ADD COLUMN definition must follow table name");
              }
              return {};
            },
            [&](const AlterTableDropColumn& drop) -> Status {
              const Status col_status = ValidateContainedSpan(drop.column_name, alter.span);
              if (!col_status.has_value()) {
                return col_status;
              }
              if (drop.column_name.begin() < alter.table.span.end()) {
                return Misuse("ALTER TABLE DROP COLUMN name must follow table name");
              }
              return {};
            },
        },
        alter.action);
  }

  [[nodiscard]] Status ValidateAnalyze(const AnalyzeStatement& analyze) {
    const Status root_status = ValidateRootSpan(analyze.span);
    if (!root_status.has_value()) {
      return root_status;
    }
    if (!analyze.target.has_value()) {
      return {};
    }
    return ValidateName(*analyze.target, analyze.span, 2U);
  }

  [[nodiscard]] Status ValidateReturningClause(std::span<const ResultColumn> returning,
                                               SourceSpan statement_span,
                                               ByteOffset& previous_end) {
    for (const ResultColumn& column : returning) {
      const Status column_status = ValidateResultColumn(column, statement_span);
      if (!column_status.has_value()) {
        return column_status;
      }
      if (column.span.begin() < previous_end) {
        return Misuse("RETURNING columns must be in source order");
      }
      previous_end = column.span.end();
    }
    return {};
  }

  [[nodiscard]] Status ValidateUpsertClause(const UpsertClause& upsert, SourceSpan statement_span,
                                            ByteOffset& previous_end) {
    const Status span_status = ValidateContainedSpan(upsert.span, statement_span);
    if (!span_status.has_value()) {
      return span_status;
    }
    if (upsert.span.begin() < previous_end) {
      return Misuse("UPSERT clauses must be in source order");
    }
    if (upsert.conflict_target.empty() && upsert.target_where.has_value()) {
      return Misuse("catch-all UPSERT clause must not have a target WHERE clause");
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
        return Misuse("UPSERT DO UPDATE requires at least one assignment");
      }
      ByteOffset assign_end = upsert.span.begin();
      for (const UpdateAssignment& assignment : upsert.update_assignments) {
        const Status a_span = ValidateContainedSpan(assignment.span, upsert.span);
        if (!a_span.has_value()) {
          return a_span;
        }
        const Status c_span = ValidateContainedSpan(assignment.column, assignment.span);
        if (!c_span.has_value()) {
          return c_span;
        }
        if (assignment.span.begin() < assign_end) {
          return Misuse("UPSERT update assignments must be in source order");
        }
        if (assignment.column.begin() != assignment.span.begin()) {
          return Misuse("UPSERT assignment must begin with its column");
        }
        const Status expr_status =
            ReferenceExpression(assignment.expression, assignment.span, std::nullopt);
        if (!expr_status.has_value()) {
          return expr_status;
        }
        assign_end = assignment.span.end();
      }
      if (upsert.update_where.has_value()) {
        const Status uw_status =
            ReferenceExpression(*upsert.update_where, upsert.span, std::nullopt);
        if (!uw_status.has_value()) {
          return uw_status;
        }
      }
    } else if (!upsert.update_assignments.empty() || upsert.update_where.has_value()) {
      return Misuse("UPSERT DO NOTHING must not have update assignments or WHERE clause");
    }
    previous_end = upsert.span.end();
    return {};
  }

  [[nodiscard]] Status ValidateInsert(const InsertStatement& insert, bool is_root = true) {
    const Status root_status =
        is_root ? ValidateRootSpan(insert.span) : ValidateRequiredSpan(insert.span);
    if (!root_status.has_value()) {
      return root_status;
    }
    if (!IsValid(insert.conflict)) {
      return Misuse("insert conflict action is invalid");
    }
    if (insert.with_clause.has_value()) {
      const SourceSpan with_span = insert.with_clause->span;
      const Status with_status = ValidateWithClause(*insert.with_clause, insert.span);
      if (!with_status.has_value()) {
        return with_status;
      }
      if (insert.table.span.begin() < with_span.end()) {
        return Misuse("INSERT WITH clause must precede its table");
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
        return Misuse("insert table alias must follow the table name");
      }
      previous_end = insert.alias->end();
    }
    for (const SourceSpan column : insert.columns) {
      const Status column_status = ValidateContainedSpan(column, insert.span);
      if (!column_status.has_value()) {
        return column_status;
      }
      if (column.begin() < previous_end) {
        return Misuse("insert columns must be in source order");
      }
      previous_end = column.end();
    }
    if (insert.source.valueless_by_exception()) {
      return Misuse("insert source variant must contain a value");
    }
    const SourceSpan source_span =
        std::visit([](const auto& source) { return source.span; }, insert.source);
    if (source_span.begin() < previous_end) {
      return Misuse("insert source must follow its target columns");
    }
    const Status source_status = std::visit(
        Overloaded{
            [this, &insert](const InsertValuesSource& values) {
              const Status span_status = ValidateContainedSpan(values.span, insert.span);
              if (!span_status.has_value()) {
                return span_status;
              }
              if (values.values.empty()) {
                return Misuse("insert values source must not be empty");
              }
              ByteOffset previous_value_end = values.span.begin();
              for (const ExpressionId expression : values.values) {
                const Status status = ReferenceExpression(expression, values.span, std::nullopt);
                if (!status.has_value()) {
                  return status;
                }
                const SourceSpan expression_span = expressions_[expression.value].span;
                if (expression_span.begin() < previous_value_end) {
                  return Misuse("insert values must be in source order");
                }
                previous_value_end = expression_span.end();
              }
              return Status{};
            },
            [this, &insert](const InsertSelectSource& select_source) {
              const Status span_status = ValidateContainedSpan(select_source.span, insert.span);
              if (!span_status.has_value()) {
                return span_status;
              }
              if (select_source.query.value >= select_queries_.size()) {
                return Misuse("insert select query reference is out of range");
              }
              if (query_reference_counts_[select_source.query.value] != 0U) {
                return Misuse("nested query must not have multiple owners");
              }
              const SelectStatement& query = select_queries_[select_source.query.value];
              if (query.span != select_source.span) {
                return Misuse("insert select source span must match its query");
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
    if (std::holds_alternative<InsertDefaultValuesSource>(insert.source) &&
        !insert.upserts.empty()) {
      return Misuse("INSERT DEFAULT VALUES must not have an ON CONFLICT clause");
    }
    bool saw_catch_all = false;
    for (const UpsertClause& upsert : insert.upserts) {
      if (saw_catch_all) {
        return Misuse("UPSERT clauses must not follow a catch-all ON CONFLICT clause");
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
      const Status ret_status =
          ValidateReturningClause(insert.returning, insert.span, previous_end);
      if (!ret_status.has_value()) {
        return ret_status;
      }
    }
    if (previous_end != insert.span.end()) {
      return Misuse("insert final clause must end the statement");
    }
    return {};
  }

  [[nodiscard]] Status ValidateUpdate(const UpdateStatement& update, bool is_root = true) {
    const Status root_status =
        is_root ? ValidateRootSpan(update.span) : ValidateRequiredSpan(update.span);
    if (!root_status.has_value()) {
      return root_status;
    }
    if (!IsValid(update.conflict)) {
      return Misuse("update conflict action is invalid");
    }
    if (update.with_clause.has_value()) {
      const SourceSpan with_span = update.with_clause->span;
      const Status with_status = ValidateWithClause(*update.with_clause, update.span);
      if (!with_status.has_value()) {
        return with_status;
      }
      if (update.table.span.begin() < with_span.end()) {
        return Misuse("UPDATE WITH clause must precede its table");
      }
    }
    const Status table_status = ValidateName(update.table, update.span, 2U);
    if (!table_status.has_value()) {
      return table_status;
    }
    if (update.assignments.empty()) {
      return Misuse("update statement requires at least one assignment");
    }
    ByteOffset previous_end = update.table.span.end();
    const Status hint_status = ValidateIndexHint(update.index_hint, update.span, previous_end);
    if (!hint_status.has_value()) {
      return hint_status;
    }
    for (const UpdateAssignment& assignment : update.assignments) {
      const Status span_status = ValidateContainedSpan(assignment.span, update.span);
      if (!span_status.has_value()) {
        return span_status;
      }
      const Status column_status = ValidateContainedSpan(assignment.column, assignment.span);
      if (!column_status.has_value()) {
        return column_status;
      }
      if (assignment.span.begin() < previous_end) {
        return Misuse("update assignments must be in source order");
      }
      if (assignment.column.begin() != assignment.span.begin()) {
        return Misuse("update assignment must begin with its column");
      }
      const Status expression_status =
          ReferenceExpression(assignment.expression, assignment.span, std::nullopt);
      if (!expression_status.has_value()) {
        return expression_status;
      }
      const SourceSpan expression_span = expressions_[assignment.expression.value].span;
      if (assignment.column.end() > expression_span.begin() ||
          expression_span.end() != assignment.span.end()) {
        return Misuse("update assignment spans are not ordered");
      }
      previous_end = assignment.span.end();
    }
    if (update.where.has_value()) {
      const Status where_status = ReferenceExpression(*update.where, update.span, std::nullopt);
      if (!where_status.has_value()) {
        return where_status;
      }
      const SourceSpan where_span = expressions_[update.where->value].span;
      if (where_span.begin() < previous_end) {
        return Misuse("update predicate must follow assignments");
      }
      previous_end = where_span.end();
    }
    if (!update.returning.empty()) {
      const Status ret_status =
          ValidateReturningClause(update.returning, update.span, previous_end);
      if (!ret_status.has_value()) {
        return ret_status;
      }
    }
    if (previous_end != update.span.end()) {
      return Misuse("final update clause must end the statement");
    }
    return {};
  }

  [[nodiscard]] Status ValidateDelete(const DeleteStatement& delete_statement,
                                      bool is_root = true) {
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
        return Misuse("DELETE WITH clause must precede its table");
      }
    }
    const Status table_status = ValidateName(delete_statement.table, delete_statement.span, 2U);
    if (!table_status.has_value()) {
      return table_status;
    }
    ByteOffset previous_end = delete_statement.table.span.end();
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
        return Misuse("delete predicate must follow the table");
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
      return Misuse("final delete clause must end the statement");
    }
    return {};
  }

  [[nodiscard]] Status ValidateTransaction(SourceSpan span) const { return ValidateRootSpan(span); }

  [[nodiscard]] Status ValidateBegin(const BeginTransactionStatement& transaction) const {
    if (!IsValid(transaction.mode)) {
      return Misuse("begin-transaction mode is invalid");
    }
    return ValidateTransaction(transaction.span);
  }

  [[nodiscard]] Status ValidateCommit(const CommitTransactionStatement& transaction) const {
    if (!IsValid(transaction.syntax)) {
      return Misuse("commit-transaction syntax is invalid");
    }
    return ValidateTransaction(transaction.span);
  }

  [[nodiscard]] Status ValidateSavepoint(SourceSpan span, SourceSpan name) const {
    const Status root_status = ValidateRootSpan(span);
    if (!root_status.has_value()) {
      return root_status;
    }
    const Status name_status = ValidateContainedSpan(name, span);
    if (!name_status.has_value()) {
      return name_status;
    }
    if (name.begin() <= span.begin() || name.end() != span.end()) {
      return Misuse("savepoint name must be the final statement component");
    }
    return {};
  }

  std::size_t source_size_;
  std::span<const Expression> expressions_;
  std::vector<std::uint8_t> reference_counts_;
  std::span<const SelectStatement> select_queries_;
  std::vector<std::uint8_t> query_reference_counts_;
  std::optional<std::size_t> query_parent_{};
  std::size_t nested_query_depth_ = 0;
};

}  // namespace

bool IsPatternOperation(BinaryOperator operation) noexcept {
  switch (operation) {
    case BinaryOperator::kLike:
    case BinaryOperator::kNotLike:
    case BinaryOperator::kGlob:
    case BinaryOperator::kNotGlob:
    case BinaryOperator::kRegexp:
    case BinaryOperator::kNotRegexp:
    case BinaryOperator::kMatch:
    case BinaryOperator::kNotMatch:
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

Result<SyntaxTree> SyntaxTree::Create(std::string source, std::vector<Expression> expressions,
                                      Statement statement,
                                      std::vector<SelectStatement> select_queries) {
  Validator validator{source.size(), std::span<const Expression>{expressions}, select_queries};
  Status status = validator.Validate(statement);
  if (!status.has_value()) {
    return std::unexpected(std::move(status.error()));
  }
  return SyntaxTree{std::move(source), std::move(expressions), std::move(statement),
                    std::move(select_queries)};
}

const Expression& SyntaxTree::expression(ExpressionId id) const noexcept {
  assert(id.value < expressions_.size());
  return expressions_[id.value];
}

const SelectStatement& SyntaxTree::select_query(SelectQueryId id) const noexcept {
  assert(id.value < select_queries_.size());
  return select_queries_[id.value];
}

}  // namespace modern_sqlite
