#ifndef MODERN_SQLITE_SYNTAX_AST_VALIDATOR_INTERNAL_HPP_
#define MODERN_SQLITE_SYNTAX_AST_VALIDATOR_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "modern_sqlite/syntax/ast.hpp"

namespace modern_sqlite::syntax_detail {

template <class... Callables>
struct Overloaded : Callables... {
  using Callables::operator()...;
};

template <class... Callables>
Overloaded(Callables...) -> Overloaded<Callables...>;

[[nodiscard]] inline Status Misuse(std::string_view message) {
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

class AstValidator final {
 public:
  AstValidator(std::size_t source_size, std::span<const Expression> expressions,
               std::span<const SelectStatement> select_queries)
      : source_size_(source_size),
        expressions_(expressions),
        reference_counts_(expressions.size(), 0),
        select_queries_(select_queries),
        query_reference_counts_(select_queries.size(), 0) {}

  [[nodiscard]] Status Validate(const Statement& statement);

 private:
  [[nodiscard]] Status ValidateRequiredSpan(SourceSpan span) const;
  [[nodiscard]] Status ValidateContainedSpan(SourceSpan span, SourceSpan owner) const;
  [[nodiscard]] Status ValidateOptionalSpan(const std::optional<SourceSpan>& span,
                                            SourceSpan owner) const;
  [[nodiscard]] Status ValidateRootSpan(SourceSpan span) const;
  [[nodiscard]] Status ValidateName(const QualifiedName& name, SourceSpan owner,
                                    std::size_t maximum_parts) const;
  [[nodiscard]] Status ReferenceExpression(ExpressionId id, SourceSpan owner,
                                           std::optional<std::size_t> parent);
  [[nodiscard]] Status ValidateWindowFrameBound(const WindowFrameBound& bound, SourceSpan owner,
                                                std::optional<std::size_t> parent);
  [[nodiscard]] Status ValidateWindowSpecification(const WindowSpecification& spec,
                                                   SourceSpan owner,
                                                   std::optional<std::size_t> parent);
  [[nodiscard]] Status ValidateExpression(std::size_t index);
  [[nodiscard]] Status ValidateResultColumn(const ResultColumn& column, SourceSpan statement_span);
  [[nodiscard]] Status ValidateIndexHint(const IndexHint& hint, SourceSpan owner,
                                         ByteOffset& previous_end) const;
  [[nodiscard]] Status ValidateTableSource(const TableSource& source, SourceSpan statement_span);
  [[nodiscard]] Status ValidateOrderingTerm(const OrderingTerm& term, SourceSpan owner,
                                            std::optional<std::size_t> maximum_index);
  [[nodiscard]] Status ValidateLimit(const LimitClause& limit, SourceSpan statement_span);
  [[nodiscard]] Status ValidateSelectCore(const SelectCore& core, SourceSpan owner);
  [[nodiscard]] Status ValidateValuesCore(const ValuesCore& core, SourceSpan owner);
  [[nodiscard]] Status ValidateQueryCore(const QueryCore& core, SourceSpan owner);
  [[nodiscard]] static SourceSpan CoreSpan(const QueryCore& core);
  [[nodiscard]] static bool IsValidMaterialization(CteMaterialization materialization) noexcept;
  [[nodiscard]] Status ValidateWithClause(const WithClause& with, SourceSpan statement_span);
  [[nodiscard]] Status ValidateSelect(const SelectStatement& select);
  [[nodiscard]] Status ValidateIndexedTerm(const IndexedTerm& term, SourceSpan owner);
  [[nodiscard]] Status ValidateIndexedTerms(std::span<const IndexedTerm> terms, SourceSpan owner);
  [[nodiscard]] Status ValidateForeignKeyClause(const ForeignKeyClause& clause,
                                                SourceSpan parent_span);
  [[nodiscard]] Status ValidateColumnConstraint(const ColumnConstraint& constraint,
                                                SourceSpan column_span);
  [[nodiscard]] Status ValidateColumn(const ColumnDefinition& column, SourceSpan statement_span);
  [[nodiscard]] Status ValidateTableConstraint(const TableConstraint& constraint,
                                               SourceSpan statement_span);
  [[nodiscard]] Status ValidateCreateTable(const CreateTableStatement& table);
  [[nodiscard]] Status ValidateCreateIndex(const CreateIndexStatement& index);
  [[nodiscard]] Status ValidateCreateView(const CreateViewStatement& view);
  [[nodiscard]] Status ValidateCreateVirtualTable(const CreateVirtualTableStatement& vtab);
  [[nodiscard]] Status ValidateCreateTrigger(const CreateTriggerStatement& trigger);
  [[nodiscard]] Status ValidateDrop(const DropStatement& drop) const;
  [[nodiscard]] Status ValidateReindex(const ReindexStatement& reindex) const;
  [[nodiscard]] Status ValidatePragma(const PragmaStatement& pragma) const;
  [[nodiscard]] Status ValidateAlterTable(const AlterTableStatement& alter);
  [[nodiscard]] Status ValidateAnalyze(const AnalyzeStatement& analyze);
  [[nodiscard]] Status ValidateReturningClause(std::span<const ResultColumn> returning,
                                               SourceSpan statement_span, ByteOffset& previous_end);
  [[nodiscard]] Status ValidateUpsertClause(const UpsertClause& upsert, SourceSpan statement_span,
                                            ByteOffset& previous_end);
  [[nodiscard]] Status ValidateInsert(const InsertStatement& insert, bool is_root = true);
  [[nodiscard]] Status ValidateUpdate(const UpdateStatement& update, bool is_root = true);
  [[nodiscard]] Status ValidateDelete(const DeleteStatement& delete_statement, bool is_root = true);
  [[nodiscard]] Status ValidateTransaction(SourceSpan span) const;
  [[nodiscard]] Status ValidateBegin(const BeginTransactionStatement& transaction) const;
  [[nodiscard]] Status ValidateCommit(const CommitTransactionStatement& transaction) const;
  [[nodiscard]] Status ValidateSavepoint(SourceSpan span, SourceSpan name) const;
  [[nodiscard]] Status ValidateAttach(const AttachDatabaseStatement& attach);
  [[nodiscard]] Status ValidateDetach(const DetachDatabaseStatement& detach) const;
  [[nodiscard]] Status ValidateVacuum(const VacuumStatement& vacuum);

  std::size_t source_size_;
  std::span<const Expression> expressions_;
  std::vector<std::uint8_t> reference_counts_;
  std::span<const SelectStatement> select_queries_;
  std::vector<std::uint8_t> query_reference_counts_;
  std::optional<std::size_t> query_parent_{};
  std::size_t nested_query_depth_ = 0;
};

}  // namespace modern_sqlite::syntax_detail

#endif  // MODERN_SQLITE_SYNTAX_AST_VALIDATOR_INTERNAL_HPP_
