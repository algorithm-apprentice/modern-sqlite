#ifndef MODERN_SQLITE_SYNTAX_AST_VALIDATOR_INTERNAL_HPP_
#define MODERN_SQLITE_SYNTAX_AST_VALIDATOR_INTERNAL_HPP_

#include <algorithm>
#include <array>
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
  return std::unexpected(Error::Create(ErrorCode::Misuse, std::string{message}));
}

[[nodiscard]] constexpr bool Contains(SourceSpan outer, SourceSpan inner) noexcept {
  return outer.begin() <= inner.begin() && inner.end() <= outer.end();
}

[[nodiscard]] constexpr bool IsValid(LiteralKind value) noexcept {
  switch (value) {
    case LiteralKind::Null:
    case LiteralKind::Integer:
    case LiteralKind::Real:
    case LiteralKind::String:
    case LiteralKind::Blob:
    case LiteralKind::CurrentDate:
    case LiteralKind::CurrentTime:
    case LiteralKind::CurrentTimestamp:
    case LiteralKind::True:
    case LiteralKind::False:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(WindowFrameUnits value) noexcept {
  switch (value) {
    case WindowFrameUnits::Range:
    case WindowFrameUnits::Rows:
    case WindowFrameUnits::Groups:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(WindowFrameBoundKind value) noexcept {
  switch (value) {
    case WindowFrameBoundKind::UnboundedPreceding:
    case WindowFrameBoundKind::Preceding:
    case WindowFrameBoundKind::CurrentRow:
    case WindowFrameBoundKind::Following:
    case WindowFrameBoundKind::UnboundedFollowing:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(WindowFrameExclude value) noexcept {
  switch (value) {
    case WindowFrameExclude::NoOthers:
    case WindowFrameExclude::CurrentRow:
    case WindowFrameExclude::Group:
    case WindowFrameExclude::Ties:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(UnaryOperator value) noexcept {
  switch (value) {
    case UnaryOperator::Positive:
    case UnaryOperator::Negative:
    case UnaryOperator::BitwiseNot:
    case UnaryOperator::Not:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(BinaryOperator value) noexcept {
  switch (value) {
    case BinaryOperator::Or:
    case BinaryOperator::And:
    case BinaryOperator::Less:
    case BinaryOperator::LessOrEqual:
    case BinaryOperator::Greater:
    case BinaryOperator::GreaterOrEqual:
    case BinaryOperator::Equal:
    case BinaryOperator::NotEqual:
    case BinaryOperator::Is:
    case BinaryOperator::IsNot:
    case BinaryOperator::Add:
    case BinaryOperator::Subtract:
    case BinaryOperator::Multiply:
    case BinaryOperator::Divide:
    case BinaryOperator::Remainder:
    case BinaryOperator::LeftShift:
    case BinaryOperator::RightShift:
    case BinaryOperator::BitwiseAnd:
    case BinaryOperator::BitwiseOr:
    case BinaryOperator::Concatenate:
    case BinaryOperator::JsonExtract:
    case BinaryOperator::JsonExtractText:
    case BinaryOperator::Like:
    case BinaryOperator::NotLike:
    case BinaryOperator::Glob:
    case BinaryOperator::NotGlob:
    case BinaryOperator::Regexp:
    case BinaryOperator::NotRegexp:
    case BinaryOperator::Match:
    case BinaryOperator::NotMatch:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(SelectQuantifier value) noexcept {
  switch (value) {
    case SelectQuantifier::Default:
    case SelectQuantifier::All:
    case SelectQuantifier::Distinct:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(CompoundOperator value) noexcept {
  switch (value) {
    case CompoundOperator::Union:
    case CompoundOperator::UnionAll:
    case CompoundOperator::Intersect:
    case CompoundOperator::Except:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(SortOrder value) noexcept {
  switch (value) {
    case SortOrder::Default:
    case SortOrder::Ascending:
    case SortOrder::Descending:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(NullOrder value) noexcept {
  switch (value) {
    case NullOrder::Default:
    case NullOrder::First:
    case NullOrder::Last:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(ConflictAction value) noexcept {
  switch (value) {
    case ConflictAction::Default:
    case ConflictAction::Rollback:
    case ConflictAction::Abort:
    case ConflictAction::Fail:
    case ConflictAction::Ignore:
    case ConflictAction::Replace:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(ForeignKeyAction value) noexcept {
  switch (value) {
    case ForeignKeyAction::NoAction:
    case ForeignKeyAction::Restrict:
    case ForeignKeyAction::SetNull:
    case ForeignKeyAction::SetDefault:
    case ForeignKeyAction::Cascade:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(ForeignKeyDeferrable value) noexcept {
  switch (value) {
    case ForeignKeyDeferrable::None:
    case ForeignKeyDeferrable::DeferrableInitiallyImmediate:
    case ForeignKeyDeferrable::DeferrableInitiallyDeferred:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(LimitSyntax value) noexcept {
  switch (value) {
    case LimitSyntax::LimitOnly:
    case LimitSyntax::OffsetKeyword:
    case LimitSyntax::Comma:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(BeginTransactionMode value) noexcept {
  switch (value) {
    case BeginTransactionMode::Deferred:
    case BeginTransactionMode::Immediate:
    case BeginTransactionMode::Exclusive:
    case BeginTransactionMode::Concurrent:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(CommitTransactionSyntax value) noexcept {
  switch (value) {
    case CommitTransactionSyntax::Commit:
    case CommitTransactionSyntax::End:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(RaiseAction value) noexcept {
  switch (value) {
    case RaiseAction::Ignore:
    case RaiseAction::Rollback:
    case RaiseAction::Abort:
    case RaiseAction::Fail:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(TriggerTiming value) noexcept {
  switch (value) {
    case TriggerTiming::Before:
    case TriggerTiming::After:
    case TriggerTiming::InsteadOf:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(TriggerEvent value) noexcept {
  switch (value) {
    case TriggerEvent::Insert:
    case TriggerEvent::Delete:
    case TriggerEvent::Update:
      return true;
  }
  return false;
}

[[nodiscard]] constexpr bool IsValid(DropObjectKind value) noexcept {
  switch (value) {
    case DropObjectKind::Table:
    case DropObjectKind::Index:
    case DropObjectKind::View:
    case DropObjectKind::Trigger:
      return true;
  }
  return false;
}

class AstValidator final {
 public:
  AstValidator(std::size_t source_size, std::span<const Expression> expressions,
               std::span<const SelectStatement> select_queries)
      : source_size_(source_size), expressions_(expressions), select_queries_(select_queries) {
    if (expressions.size() <= kInlineExprCounts) {
      std::fill_n(inline_reference_counts_.data(), expressions.size(), std::uint8_t{0});
      reference_counts_ =
          std::span<std::uint8_t>{inline_reference_counts_}.first(expressions.size());
    } else {
      heap_reference_counts_.assign(expressions.size(), std::uint8_t{0});
      reference_counts_ = std::span<std::uint8_t>{heap_reference_counts_};
    }
    if (select_queries.size() <= kInlineQueryCounts) {
      std::fill_n(inline_query_reference_counts_.data(), select_queries.size(), std::uint8_t{0});
      query_reference_counts_ =
          std::span<std::uint8_t>{inline_query_reference_counts_}.first(select_queries.size());
    } else {
      heap_query_reference_counts_.assign(select_queries.size(), std::uint8_t{0});
      query_reference_counts_ = std::span<std::uint8_t>{heap_query_reference_counts_};
    }
  }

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
  [[nodiscard]] Status ValidateUpdateAssignment(const UpdateAssignment& assignment,
                                                SourceSpan owner_span, ByteOffset& previous_end);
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

  static constexpr std::size_t kInlineExprCounts = 128U;
  static constexpr std::size_t kInlineQueryCounts = 16U;

  std::size_t source_size_;
  std::span<const Expression> expressions_;
  std::array<std::uint8_t, kInlineExprCounts> inline_reference_counts_{};
  std::vector<std::uint8_t> heap_reference_counts_;
  std::span<std::uint8_t> reference_counts_;
  std::span<const SelectStatement> select_queries_;
  std::array<std::uint8_t, kInlineQueryCounts> inline_query_reference_counts_{};
  std::vector<std::uint8_t> heap_query_reference_counts_;
  std::span<std::uint8_t> query_reference_counts_;
  std::optional<std::size_t> query_parent_{};
  std::size_t nested_query_depth_ = 0;
};

}  // namespace modern_sqlite::syntax_detail

#endif  // MODERN_SQLITE_SYNTAX_AST_VALIDATOR_INTERNAL_HPP_
