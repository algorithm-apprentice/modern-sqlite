#include "statement_binder_internal.hpp"

namespace modern_sqlite {

using binder_detail::BinderError;
using binder_detail::IsValueLiteralKind;
using binder_detail::LiteralTokenMatchesKind;
using binder_detail::MaterializeLiteralValue;
using binder_detail::NonnegativeIntegerLiteralValue;
using binder_detail::ValueBinderError;

bool BoundLiteralTokenExpression::operator==(
    const BoundLiteralTokenExpression& other) const noexcept {
  if (kind != other.kind) {
    return false;
  }
  if (kind == LiteralKind::kInteger) {
    const auto left = NonnegativeIntegerLiteralValue(token.bytes());
    const auto right = NonnegativeIntegerLiteralValue(other.token.bytes());
    if (left.has_value() && right.has_value()) {
      return left == right;
    }
  }
  return token.bytes() == other.token.bytes();
}

std::expected<SqlValue, BindError> MaterializeBoundLiteral(
    const BoundLiteralTokenExpression& literal, SourceSpan span, bool negative) {
  if (!IsValueLiteralKind(literal.kind) ||
      !LiteralTokenMatchesKind(literal.kind, literal.token.bytes())) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "literal token does not match its bound kind"));
  }
  return MaterializeLiteralValue(literal.kind, literal.token.bytes(), span, negative);
}

std::expected<void, BindError> ValidateDistinctAggregateArgumentCount(std::size_t argument_count,
                                                                      SourceSpan span) {
  if (argument_count != 1U) {
    return std::unexpected(ValueBinderError(BindErrorCode::kWrongFunctionArity, span,
                                            "DISTINCT aggregates must have exactly one argument"));
  }
  return {};
}

namespace {

template <typename State>
[[nodiscard]] const BoundSelect& MutationQueryOwner(const State& state) noexcept {
  if (!state.query_owner.has_value()) {
    std::terminate();
  }
  return *state.query_owner;
}

}  // namespace

std::optional<BoundSourceLeafIdentity> BoundSourceLeafIdentityOf(
    const BoundExpression& expression, std::span<const BoundSourceColumn> source_columns) noexcept {
  if (const auto* column = std::get_if<BoundColumnExpression>(&expression.payload);
      column != nullptr) {
    if (column->column.value() >= source_columns.size()) {
      std::terminate();
    }
    const BoundSourceColumn& source = source_columns[column->column.value()];
    return BoundSourceLeafIdentity{
        .source = source.source,
        .column =
            source.rowid_alias ? std::nullopt : std::optional<BoundSourceColumnId>{column->column},
    };
  }
  if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expression.payload);
      rowid != nullptr) {
    return BoundSourceLeafIdentity{.source = rowid->source};
  }
  return std::nullopt;
}

std::optional<std::int32_t> BoundExpressionIntegerLiteralValue(
    std::span<const BoundExpression> expressions, BoundExpressionId id) noexcept {
  bool negative = false;
  while (id.value() < expressions.size()) {
    const BoundExpression& expression = expressions[id.value()];
    if (const auto* literal = std::get_if<BoundLiteralTokenExpression>(&expression.payload);
        literal != nullptr) {
      if (literal->kind != LiteralKind::kInteger) {
        return std::nullopt;
      }
      const auto magnitude = NonnegativeIntegerLiteralValue(literal->token.bytes());
      if (!magnitude.has_value()) {
        return std::nullopt;
      }
      return negative ? -*magnitude : *magnitude;
    }
    if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
        literal != nullptr) {
      const std::optional<std::int64_t> value = literal->value.integer_value();
      if (literal->boolean_keyword || !value.has_value() || *value < 0 ||
          *value > std::numeric_limits<std::int32_t>::max()) {
        return std::nullopt;
      }
      const auto magnitude = static_cast<std::int32_t>(*value);
      return negative ? -magnitude : magnitude;
    }
    const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
    if (unary == nullptr ||
        (unary->operation != BoundUnaryOperation::kPositive &&
         unary->operation != BoundUnaryOperation::kNegative) ||
        unary->operand >= id) {
      return std::nullopt;
    }
    negative = negative != (unary->operation == BoundUnaryOperation::kNegative);
    id = unary->operand;
  }
  return std::nullopt;
}

bool BoundExpressionIsIntegerOne(std::span<const BoundExpression> expressions,
                                 BoundExpressionId id) noexcept {
  const auto value = BoundExpressionIntegerLiteralValue(expressions, id);
  return value.has_value() && *value == 1;
}

bool BoundExpressionContainsQuery(std::span<const BoundExpression> expressions,
                                  BoundExpressionId id,
                                  std::span<const BoundAggregateInvocation> invocations) {
  assert(id.value() < expressions.size());
  const auto child_at = [&](BoundExpressionId parent,
                            std::size_t index) -> std::optional<BoundExpressionId> {
    const auto& expression = expressions[parent.value()];
    const auto* aggregate = std::get_if<BoundAggregateCallExpression>(&expression.payload);
    if (aggregate == nullptr) {
      return binder_detail::OrdinaryExpressionChild(expression, index);
    }
    assert(aggregate->invocation.value() < invocations.size());
    const auto& invocation = invocations[aggregate->invocation.value()];
    if (index < invocation.arguments.size()) {
      return invocation.arguments[index];
    }
    index -= invocation.arguments.size();
    if (invocation.filter.has_value()) {
      if (index == 0U) {
        return invocation.filter;
      }
      --index;
    }
    return index < invocation.order_by.size() ? std::optional{invocation.order_by[index].expression}
                                              : std::nullopt;
  };
  struct Frame {
    BoundExpressionId expression;
    std::size_t next_child = 0;
  };
  compiler_detail::ContinuationStack<Frame> pending;
  Frame current{.expression = id};
  while (true) {
    const auto& payload = expressions[current.expression.value()].payload;
    if (std::holds_alternative<BoundSubqueryExpression>(payload)) {
      return true;
    }
    if (const auto* membership = std::get_if<BoundInExpression>(&payload);
        membership != nullptr && membership->query.has_value()) {
      return true;
    }
    const auto child = child_at(current.expression, current.next_child);
    if (child.has_value()) {
      ++current.next_child;
      assert(child->value() < expressions.size());
      const auto& child_payload = expressions[child->value()].payload;
      if (std::holds_alternative<BoundSubqueryExpression>(child_payload)) {
        return true;
      }
      if (const auto* child_in = std::get_if<BoundInExpression>(&child_payload);
          child_in != nullptr && child_in->query.has_value()) {
        return true;
      }
      if (child_at(*child, 0).has_value()) {
        if (child_at(current.expression, current.next_child).has_value()) {
          pending.Push(Frame{current});
        }
        current = Frame{.expression = *child};
      }
    } else if (pending.empty()) {
      return false;
    } else {
      current = pending.Pop();
    }
  }
}

bool BoundQueryHasSingleRowDemand(const BoundQuery& query,
                                  std::span<const BoundExpression> expressions) noexcept {
  return query.limit.has_value() && !query.limit->offset.has_value() &&
         BoundExpressionIsIntegerOne(expressions, query.limit->limit);
}

bool BoundQueryCanOmitSetComparisons(const BoundQuery& query,
                                     std::span<const BoundExpression> expressions) noexcept {
  return query.destination != BoundQueryDestination::kClient && query.order_by.empty() &&
         BoundQueryHasSingleRowDemand(query, expressions) &&
         std::ranges::all_of(query.compound_operators, [](CompoundOperator operation) {
           return operation == CompoundOperator::kUnion || operation == CompoundOperator::kUnionAll;
         });
}

bool BoundQueryRequiresResultValues(const BoundQuery& query,
                                    std::span<const BoundExpression> expressions) noexcept {
  const bool compares_rows = std::ranges::any_of(
      query.compound_operators,
      [](CompoundOperator operation) { return operation != CompoundOperator::kUnionAll; });
  return query.destination != BoundQueryDestination::kExists ||
         (compares_rows && !BoundQueryCanOmitSetComparisons(query, expressions));
}

bool BoundValuesGenerateOnlyFirstRow(const BoundQuery& query,
                                     BoundValuesEvaluationSchedule schedule,
                                     std::span<const BoundValuesChunk> chunks) noexcept {
  return (query.destination == BoundQueryDestination::kScalar ||
          query.destination == BoundQueryDestination::kExists) &&
         query.core_count == 1U && schedule == BoundValuesEvaluationSchedule::kConsumerFiltered &&
         std::ranges::all_of(chunks, [](const BoundValuesChunk& chunk) {
           return chunk.schedule == BoundValuesEvaluationSchedule::kConsumerFiltered;
         });
}

std::span<const BoundResultColumn> BoundCoreResultColumns(const BoundQueryCore& core) noexcept {
  if (const auto* select = std::get_if<BoundSelectCore>(&core)) {
    return select->result_columns;
  }
  if (const auto* values = std::get_if<BoundValuesCore>(&core)) {
    return values->result_columns;
  }
  std::terminate();
}

std::optional<BoundCollationId> BoundCompoundResultCollation(
    std::span<const BoundQueryCore> cores, std::span<const BoundExpression> expressions,
    std::size_t column) noexcept {
  for (const BoundQueryCore& core : cores) {
    const auto results = BoundCoreResultColumns(core);
    assert(column < results.size());
    const BoundExpressionId expression = results[column].expression;
    assert(expression.value() < expressions.size());
    if (const auto collation = expressions[expression.value()].properties.collation;
        collation.has_value()) {
      return collation;
    }
  }
  return std::nullopt;
}

bool BoundQueryHasCompoundOrderWrapper(const BoundQuery& query) noexcept {
  return std::ranges::any_of(
             query.compound_operators,
             [](CompoundOperator operation) { return operation != CompoundOperator::kUnionAll; }) &&
         std::ranges::any_of(query.order_by,
                             [](const BoundOrderingTerm& term) { return term.explicit_collation; });
}

bool BoundCompoundRequiresMerge(CompoundOperator operation, bool ordered, bool limit_one) noexcept {
  return ordered || (operation != CompoundOperator::kUnionAll &&
                     (operation != CompoundOperator::kUnion || !limit_one));
}

std::optional<std::size_t> BoundCompoundSplit(std::span<const CompoundOperator> operations,
                                              bool merge) noexcept {
  if (operations.empty()) {
    return std::nullopt;
  }
  const CompoundOperator operation = operations.back();
  constexpr std::size_t kMinimumBalancedInputs = 4;
  std::size_t inputs = 1;
  if (merge &&
      (operation == CompoundOperator::kUnionAll || operation == CompoundOperator::kUnion)) {
    for (std::size_t index = operations.size(); index != 0U && operations[index - 1U] == operation;
         --index) {
      ++inputs;
    }
  }
  return inputs < kMinimumBalancedInputs ? operations.size()
                                         : operations.size() + 1U - (inputs + 1U) / 2U;
}

BoundExpressionKind BoundExpressionKindOf(const BoundExpression& expression) noexcept {
  return static_cast<BoundExpressionKind>(expression.payload.index());
}

std::string_view BoundExpressionKindName(BoundExpressionKind kind) noexcept {
  switch (kind) {
    case BoundExpressionKind::kLiteral:
      return "literal";
    case BoundExpressionKind::LiteralToken:
      return "literal_token";
    case BoundExpressionKind::kColumn:
      return "column";
    case BoundExpressionKind::kRowId:
      return "rowid";
    case BoundExpressionKind::kParameter:
      return "parameter";
    case BoundExpressionKind::kUnary:
      return "unary";
    case BoundExpressionKind::kBinary:
      return "binary";
    case BoundExpressionKind::kComparison:
      return "comparison";
    case BoundExpressionKind::kTruthTest:
      return "truth_test";
    case BoundExpressionKind::kAliasReference:
      return "alias_reference";
    case BoundExpressionKind::kScalarCall:
      return "scalar_call";
    case BoundExpressionKind::kAggregateCall:
      return "aggregate_call";
    case BoundExpressionKind::kWindowCall:
      return "window_call";
    case BoundExpressionKind::kSubquery:
      return "subquery";
    case BoundExpressionKind::In:
      return "in";
    case BoundExpressionKind::kCoalesce:
      return "coalesce";
    case BoundExpressionKind::kConditional:
      return "conditional";
    case BoundExpressionKind::kLikelihood:
      return "likelihood";
    case BoundExpressionKind::kCollate:
      return "collate";
    case BoundExpressionKind::Cast:
      return "cast";
    case BoundExpressionKind::Between:
      return "between";
    case BoundExpressionKind::Case:
      return "case";
    case BoundExpressionKind::kCurrentTime:
      return "current_time";
    case BoundExpressionKind::kRaise:
      return "raise";
    case BoundExpressionKind::kAffinity:
      return "affinity";
  }
  return "unknown";
}

std::string_view BindErrorCodeName(BindErrorCode code) noexcept {
  switch (code) {
    case BindErrorCode::kInvalidInput:
      return "invalid_input";
    case BindErrorCode::kUnsupportedFeature:
      return "unsupported_feature";
    case BindErrorCode::kNoSuchTable:
      return "no_such_table";
    case BindErrorCode::kNoSuchColumn:
      return "no_such_column";
    case BindErrorCode::kAmbiguousColumn:
      return "ambiguous_column";
    case BindErrorCode::kNoTablesSpecified:
      return "no_tables_specified";
    case BindErrorCode::kNoSuchFunction:
      return "no_such_function";
    case BindErrorCode::kWrongFunctionArity:
      return "wrong_function_arity";
    case BindErrorCode::kAggregateMisuse:
      return "aggregate_misuse";
    case BindErrorCode::kHavingWithoutAggregate:
      return "having_without_aggregate";
    case BindErrorCode::kNoSuchCollation:
      return "no_such_collation";
    case BindErrorCode::kOrderByTermOutOfRange:
      return "order_by_term_out_of_range";
    case BindErrorCode::kGroupByTermOutOfRange:
      return "group_by_term_out_of_range";
    case BindErrorCode::kCompoundOrderByTerm:
      return "compound_order_by_term";
    case BindErrorCode::kCompoundColumnCount:
      return "compound_column_count";
    case BindErrorCode::kValuesColumnCount:
      return "values_column_count";
    case BindErrorCode::kInvalidLiteral:
      return "invalid_literal";
    case BindErrorCode::InvalidDefault:
      return "invalid_default";
    case BindErrorCode::kInvalidVariableNumber:
      return "invalid_variable_number";
    case BindErrorCode::kParameterLimitExceeded:
      return "parameter_limit_exceeded";
    case BindErrorCode::kFunctionArgumentLimitExceeded:
      return "function_argument_limit_exceeded";
    case BindErrorCode::kAggregateTermLimitExceeded:
      return "aggregate_term_limit_exceeded";
    case BindErrorCode::kResultColumnLimitExceeded:
      return "result_column_limit_exceeded";
    case BindErrorCode::kColumnCountMismatch:
      return "column_count_mismatch";
    case BindErrorCode::kDuplicateColumn:
      return "duplicate_column";
    case BindErrorCode::kTableAlreadyExists:
      return "table_already_exists";
    case BindErrorCode::kIndexAlreadyExists:
      return "index_already_exists";
    case BindErrorCode::kViewAlreadyExists:
      return "view_already_exists";
    case BindErrorCode::kTriggerAlreadyExists:
      return "trigger_already_exists";
    case BindErrorCode::kNoSuchIndex:
      return "no_such_index";
    case BindErrorCode::kNoSuchView:
      return "no_such_view";
    case BindErrorCode::kNoSuchTrigger:
      return "no_such_trigger";
    case BindErrorCode::kObjectNameReserved:
      return "object_name_reserved";
    case BindErrorCode::kIndexedTableUnsupported:
      return "indexed_table_unsupported";
    case BindErrorCode::kJoinConditionScope:
      return "join_condition_scope";
    case BindErrorCode::kExpressionDepthExceeded:
      return "expression_depth_exceeded";
    case BindErrorCode::kInternalInvariant:
      return "internal_invariant";
  }
  return "unknown";
}

ErrorCode BindError::base_error_code() const noexcept {
  switch (code) {
    case BindErrorCode::kInvalidInput:
      return ErrorCode::kMisuse;
    case BindErrorCode::kParameterLimitExceeded:
    case BindErrorCode::kAggregateTermLimitExceeded:
    case BindErrorCode::kResultColumnLimitExceeded:
      return ErrorCode::kTooLarge;
    case BindErrorCode::kOrderByTermOutOfRange:
    case BindErrorCode::kGroupByTermOutOfRange:
    case BindErrorCode::kCompoundOrderByTerm:
    case BindErrorCode::kCompoundColumnCount:
    case BindErrorCode::kValuesColumnCount:
      return ErrorCode::kGeneric;
    case BindErrorCode::kIndexedTableUnsupported:
      return ErrorCode::kProtocol;
    case BindErrorCode::kInternalInvariant:
      return ErrorCode::kInternal;
    case BindErrorCode::kUnsupportedFeature:
    case BindErrorCode::kNoSuchTable:
    case BindErrorCode::kNoSuchColumn:
    case BindErrorCode::kAmbiguousColumn:
    case BindErrorCode::kJoinConditionScope:
    case BindErrorCode::kExpressionDepthExceeded:
    case BindErrorCode::kNoTablesSpecified:
    case BindErrorCode::kNoSuchFunction:
    case BindErrorCode::kWrongFunctionArity:
    case BindErrorCode::kFunctionArgumentLimitExceeded:
    case BindErrorCode::kAggregateMisuse:
    case BindErrorCode::kHavingWithoutAggregate:
    case BindErrorCode::kNoSuchCollation:
    case BindErrorCode::kInvalidLiteral:
    case BindErrorCode::InvalidDefault:
    case BindErrorCode::kInvalidVariableNumber:
    case BindErrorCode::kColumnCountMismatch:
    case BindErrorCode::kDuplicateColumn:
    case BindErrorCode::kTableAlreadyExists:
    case BindErrorCode::kIndexAlreadyExists:
    case BindErrorCode::kViewAlreadyExists:
    case BindErrorCode::kTriggerAlreadyExists:
    case BindErrorCode::kNoSuchIndex:
    case BindErrorCode::kNoSuchView:
    case BindErrorCode::kNoSuchTrigger:
    case BindErrorCode::kObjectNameReserved:
      return ErrorCode::kGeneric;
  }
  return ErrorCode::kInternal;
}

BindEnvironment BindEnvironment::Core() noexcept {
  static const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  return BindEnvironment{CoreFunctionRegistry(), collations, 0, nullptr};
}

BoundSelect::BoundSelect(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundSelect::BoundSelect(BoundSelect&&) noexcept = default;

BoundSelect& BoundSelect::operator=(BoundSelect&&) noexcept = default;

BoundSelect::~BoundSelect() = default;

bool BoundSelect::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundSelect::source() const noexcept {
  return impl_ != nullptr ? impl_->syntax.source() : Utf8View{};
}

std::expected<bool, BindError> NativeBoundExpressionsEquivalent(const BoundSelect& owner,
                                                                BoundExpressionId left_id,
                                                                BoundExpressionId right_id) {
  if (owner.impl_ == nullptr) {
    return std::unexpected(BinderError(BindErrorCode::kInvalidInput, {},
                                       "native comparison requires a valid owner and expressions"));
  }
  auto valid = owner.impl_->ValidateNativeComparisonOperands(left_id, right_id);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return owner.impl_->NativeComparison().NativeExpressionsEquivalent(left_id, right_id);
}

std::expected<bool, BindError> NativeBoundExpressionMatchesInteger(const BoundSelect& owner,
                                                                   BoundExpressionId id,
                                                                   std::int32_t value) {
  if (owner.impl_ == nullptr) {
    return std::unexpected(BinderError(BindErrorCode::kInvalidInput, {},
                                       "native comparison requires a valid owner and expressions"));
  }
  auto valid = owner.impl_->ValidateNativeComparisonOperands(id, id);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return owner.impl_->NativeComparison().NativeExpressionMatchesInteger(id, value);
}

const CatalogSnapshot* BoundSelect::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

std::uint64_t BoundSelect::registration_generation() const noexcept {
  return impl_ != nullptr ? impl_->registration_generation : 0;
}

std::span<const BoundTableSource> BoundSelect::table_sources() const noexcept {
  if (impl_ == nullptr || impl_->root_query.core_count == 0U) {
    return {};
  }
  const auto* core = std::get_if<BoundSelectCore>(&impl_->query_cores.front());
  return core != nullptr ? std::span<const BoundTableSource>{core->table_sources}
                         : std::span<const BoundTableSource>{};
}

std::span<const BoundSourceColumn> BoundSelect::source_columns() const noexcept {
  return impl_ != nullptr ? std::span<const BoundSourceColumn>{impl_->source_columns}
                          : std::span<const BoundSourceColumn>{};
}

std::span<const std::string> BoundSelect::registered_collations() const noexcept {
  return impl_ != nullptr ? std::span<const std::string>{impl_->registered_collations}
                          : std::span<const std::string>{};
}

std::span<const BoundCollation> BoundSelect::collations() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCollation>{impl_->collations}
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundSelect::functions() const noexcept {
  return impl_ != nullptr ? std::span<const BoundScalarFunction>{impl_->functions}
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundAggregateFunction> BoundSelect::aggregate_functions() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAggregateFunction>{impl_->aggregate_functions}
                          : std::span<const BoundAggregateFunction>{};
}

std::span<const BoundAggregateInvocation> BoundSelect::aggregate_invocations() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAggregateInvocation>{impl_->aggregate_invocations}
                          : std::span<const BoundAggregateInvocation>{};
}

std::span<const BoundParameter> BoundSelect::parameters() const noexcept {
  return impl_ != nullptr ? std::span<const BoundParameter>{impl_->parameters}
                          : std::span<const BoundParameter>{};
}

std::span<const BoundExpression> BoundSelect::expressions() const noexcept {
  return impl_ != nullptr ? std::span<const BoundExpression>{impl_->expressions}
                          : std::span<const BoundExpression>{};
}

std::span<const BoundValuesGenerationRoot> BoundSelect::native_values_generation_roots()
    const noexcept {
  return impl_ != nullptr
             ? std::span<const BoundValuesGenerationRoot>{impl_->native_values_generation_roots}
             : std::span<const BoundValuesGenerationRoot>{};
}

const BoundExpression& BoundSelect::expression(BoundExpressionId id) const noexcept {
  return impl_->expressions[id.value()];
}

void BoundSelect::MaskColumnExpressionToNull(BoundExpressionId id) noexcept {
  if (impl_ == nullptr || id.value() >= impl_->expressions.size()) {
    return;
  }
  BoundExpression& expr = impl_->expressions[id.value()];
  expr.payload = BoundLiteralExpression{};
  expr.properties.affinity = TypeAffinity::kNone;
  expr.properties.truth_hint = BoundTruthHint::kNone;
}

const BoundQuery& BoundSelect::root_query() const noexcept { return impl_->root_query; }

const BoundQuery& BoundSelect::query(BoundQueryId id) const noexcept {
  if (impl_ == nullptr || id.value() >= query_count()) {
    std::terminate();
  }
  return id.value() == 0U ? impl_->root_query : impl_->nested_queries[id.value() - 1U];
}

std::size_t BoundSelect::query_count() const noexcept {
  return impl_ != nullptr ? impl_->nested_queries.size() + 1U : 0U;
}

std::span<const BoundQueryCore> BoundSelect::query_cores() const noexcept {
  return impl_ != nullptr ? std::span<const BoundQueryCore>{impl_->query_cores}
                          : std::span<const BoundQueryCore>{};
}

std::span<const CompoundOperator> BoundSelect::compound_operators() const noexcept {
  return impl_ != nullptr ? std::span<const CompoundOperator>{impl_->root_query.compound_operators}
                          : std::span<const CompoundOperator>{};
}

std::span<const BoundCollationId> BoundSelect::compound_collations() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCollationId>{impl_->root_query.compound_collations}
                          : std::span<const BoundCollationId>{};
}

std::span<const BoundResultColumn> BoundSelect::result_columns() const noexcept {
  return impl_ != nullptr ? std::span<const BoundResultColumn>{impl_->root_query.output_columns}
                          : std::span<const BoundResultColumn>{};
}

std::optional<BoundExpressionId> BoundSelect::where_expression() const noexcept {
  if (impl_ == nullptr || impl_->root_query.core_count == 0U) {
    return std::nullopt;
  }
  const auto* core = std::get_if<BoundSelectCore>(&impl_->query_cores.front());
  return core != nullptr ? core->where : std::nullopt;
}

std::span<const BoundOrderingTerm> BoundSelect::order_by() const noexcept {
  return impl_ != nullptr ? std::span<const BoundOrderingTerm>{impl_->root_query.order_by}
                          : std::span<const BoundOrderingTerm>{};
}

const BoundLimit* BoundSelect::limit() const noexcept {
  return impl_ != nullptr && impl_->root_query.limit.has_value() ? &*impl_->root_query.limit
                                                                 : nullptr;
}

BindSelectResult BindSelectStatement(SyntaxTree tree, CatalogSnapshotPtr catalog,
                                     BindEnvironment environment, BindOptions options) {
  binder_detail::StatementBinder binder(std::move(tree), std::move(catalog), environment, options);
  BindSelectResult result = binder.RunSelect();
  if (!result.has_value()) {
    result.error().requires_schema_check = binder.requires_schema_check();
  }
  return result;
}

BoundInsert::BoundInsert(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundInsert::BoundInsert(BoundInsert&&) noexcept = default;

BoundInsert& BoundInsert::operator=(BoundInsert&&) noexcept = default;

BoundInsert::~BoundInsert() = default;

bool BoundInsert::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundInsert::source() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).source() : Utf8View{};
}

const CatalogSnapshot* BoundInsert::catalog() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).catalog() : nullptr;
}

CatalogVersion BoundInsert::required_catalog_version() const noexcept {
  const CatalogSnapshot* snapshot = catalog();
  return snapshot != nullptr ? snapshot->version() : CatalogVersion{};
}

std::uint64_t BoundInsert::registration_generation() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).registration_generation() : 0;
}

const BoundMutationTarget& BoundInsert::target() const noexcept { return impl_->target; }

std::span<const BoundParameter> BoundInsert::parameters() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).parameters()
                          : std::span<const BoundParameter>{};
}

std::span<const BoundCollation> BoundInsert::collations() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).collations()
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundInsert::functions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).functions()
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundExpression> BoundInsert::expressions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).expressions()
                          : std::span<const BoundExpression>{};
}

const BoundExpression& BoundInsert::expression(BoundExpressionId id) const noexcept {
  return MutationQueryOwner(*impl_).expression(id);
}

const BoundSelect* BoundInsert::query_owner() const noexcept {
  return impl_ != nullptr ? &MutationQueryOwner(*impl_) : nullptr;
}

ConflictAction BoundInsert::conflict_action() const noexcept {
  return impl_ != nullptr ? impl_->conflict : ConflictAction::kDefault;
}

std::span<const BoundInsertValue> BoundInsert::values() const noexcept {
  return impl_ != nullptr ? std::span<const BoundInsertValue>{impl_->values}
                          : std::span<const BoundInsertValue>{};
}

std::optional<BoundQueryId> BoundInsert::source_query() const noexcept {
  return impl_ != nullptr ? impl_->source_query : std::nullopt;
}

std::span<const BoundInsertTargetField> BoundInsert::target_fields() const noexcept {
  return impl_ != nullptr ? std::span<const BoundInsertTargetField>{impl_->target_fields}
                          : std::span<const BoundInsertTargetField>{};
}

bool BoundInsert::default_values() const noexcept {
  return impl_ != nullptr && impl_->default_values;
}

bool BoundInsert::explicit_columns() const noexcept {
  return impl_ != nullptr && impl_->explicit_columns;
}

BoundUpdate::BoundUpdate(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundUpdate::BoundUpdate(BoundUpdate&&) noexcept = default;

BoundUpdate& BoundUpdate::operator=(BoundUpdate&&) noexcept = default;

BoundUpdate::~BoundUpdate() = default;

bool BoundUpdate::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundUpdate::source() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).source() : Utf8View{};
}

const CatalogSnapshot* BoundUpdate::catalog() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).catalog() : nullptr;
}

CatalogVersion BoundUpdate::required_catalog_version() const noexcept {
  const CatalogSnapshot* snapshot = catalog();
  return snapshot != nullptr ? snapshot->version() : CatalogVersion{};
}

std::uint64_t BoundUpdate::registration_generation() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).registration_generation() : 0;
}

const BoundMutationTarget& BoundUpdate::target() const noexcept { return impl_->target; }

std::span<const BoundSourceColumn> BoundUpdate::source_columns() const noexcept {
  return impl_ != nullptr
             ? MutationQueryOwner(*impl_).source_columns().first(impl_->target.columns.size())
             : std::span<const BoundSourceColumn>{};
}

std::span<const BoundParameter> BoundUpdate::parameters() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).parameters()
                          : std::span<const BoundParameter>{};
}

std::span<const BoundCollation> BoundUpdate::collations() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).collations()
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundUpdate::functions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).functions()
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundExpression> BoundUpdate::expressions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).expressions()
                          : std::span<const BoundExpression>{};
}

const BoundExpression& BoundUpdate::expression(BoundExpressionId id) const noexcept {
  return MutationQueryOwner(*impl_).expression(id);
}

const BoundSelect* BoundUpdate::query_owner() const noexcept {
  return impl_ != nullptr ? &MutationQueryOwner(*impl_) : nullptr;
}

ConflictAction BoundUpdate::conflict_action() const noexcept {
  return impl_ != nullptr ? impl_->conflict : ConflictAction::kDefault;
}

std::span<const BoundUpdateAssignment> BoundUpdate::assignments() const noexcept {
  return impl_ != nullptr ? std::span<const BoundUpdateAssignment>{impl_->assignments}
                          : std::span<const BoundUpdateAssignment>{};
}

std::optional<BoundExpressionId> BoundUpdate::where_expression() const noexcept {
  return impl_ != nullptr ? impl_->where : std::nullopt;
}

bool BoundUpdate::changes_rowid() const noexcept {
  return impl_ != nullptr && impl_->changes_rowid;
}

BoundDelete::BoundDelete(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundDelete::BoundDelete(BoundDelete&&) noexcept = default;

BoundDelete& BoundDelete::operator=(BoundDelete&&) noexcept = default;

BoundDelete::~BoundDelete() = default;

bool BoundDelete::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundDelete::source() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).source() : Utf8View{};
}

const CatalogSnapshot* BoundDelete::catalog() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).catalog() : nullptr;
}

CatalogVersion BoundDelete::required_catalog_version() const noexcept {
  const CatalogSnapshot* snapshot = catalog();
  return snapshot != nullptr ? snapshot->version() : CatalogVersion{};
}

std::uint64_t BoundDelete::registration_generation() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).registration_generation() : 0;
}

const BoundMutationTarget& BoundDelete::target() const noexcept { return impl_->target; }

std::span<const BoundSourceColumn> BoundDelete::source_columns() const noexcept {
  return impl_ != nullptr
             ? MutationQueryOwner(*impl_).source_columns().first(impl_->target.columns.size())
             : std::span<const BoundSourceColumn>{};
}

std::span<const BoundParameter> BoundDelete::parameters() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).parameters()
                          : std::span<const BoundParameter>{};
}

std::span<const BoundCollation> BoundDelete::collations() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).collations()
                          : std::span<const BoundCollation>{};
}

std::span<const BoundScalarFunction> BoundDelete::functions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).functions()
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundExpression> BoundDelete::expressions() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).expressions()
                          : std::span<const BoundExpression>{};
}

const BoundExpression& BoundDelete::expression(BoundExpressionId id) const noexcept {
  return MutationQueryOwner(*impl_).expression(id);
}

const BoundSelect* BoundDelete::query_owner() const noexcept {
  return impl_ != nullptr ? &MutationQueryOwner(*impl_) : nullptr;
}

std::optional<BoundExpressionId> BoundDelete::where_expression() const noexcept {
  return impl_ != nullptr ? impl_->where : std::nullopt;
}

BoundCreateTable::BoundCreateTable(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundCreateTable::BoundCreateTable(BoundCreateTable&&) noexcept = default;

BoundCreateTable& BoundCreateTable::operator=(BoundCreateTable&&) noexcept = default;

BoundCreateTable::~BoundCreateTable() = default;

bool BoundCreateTable::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundCreateTable::source() const noexcept {
  return impl_ != nullptr ? Utf8View{impl_->source} : Utf8View{};
}

const CatalogSnapshot* BoundCreateTable::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

CatalogVersion BoundCreateTable::required_catalog_version() const noexcept {
  return impl_ != nullptr && impl_->catalog != nullptr ? impl_->catalog->version()
                                                       : CatalogVersion{};
}

std::string_view BoundCreateTable::table_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->table_name} : std::string_view{};
}

std::uint16_t BoundCreateTable::database_index() const noexcept {
  const auto* const impl = impl_.get();
  return impl != nullptr ? impl->database_index : kMainDatabaseIndex;
}

std::string_view BoundCreateTable::schema_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->schema_name} : std::string_view{};
}

bool BoundCreateTable::if_not_exists() const noexcept {
  return impl_ != nullptr && impl_->if_not_exists;
}

bool BoundCreateTable::no_op() const noexcept { return impl_ != nullptr && impl_->no_op; }

std::string_view BoundCreateTable::canonical_sql() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->canonical_sql} : std::string_view{};
}

std::span<const BoundCreateColumn> BoundCreateTable::columns() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCreateColumn>{impl_->columns}
                          : std::span<const BoundCreateColumn>{};
}

std::optional<ColumnId> BoundCreateTable::rowid_alias() const noexcept {
  return impl_ != nullptr ? impl_->rowid_alias : std::nullopt;
}

std::span<const BoundCreateAutoIndex> BoundCreateTable::auto_indexes() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCreateAutoIndex>{impl_->auto_indexes}
                          : std::span<const BoundCreateAutoIndex>{};
}

bool BoundCreateTable::autoincrement() const noexcept {
  return impl_ != nullptr && impl_->autoincrement;
}

bool BoundCreateTable::creates_sqlite_sequence() const noexcept {
  return impl_ != nullptr && impl_->creates_sqlite_sequence;
}

BoundCreateIndex::BoundCreateIndex(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundCreateIndex::BoundCreateIndex(BoundCreateIndex&&) noexcept = default;

BoundCreateIndex& BoundCreateIndex::operator=(BoundCreateIndex&&) noexcept = default;

BoundCreateIndex::~BoundCreateIndex() = default;

bool BoundCreateIndex::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundCreateIndex::source() const noexcept {
  return impl_ != nullptr ? Utf8View{impl_->source} : Utf8View{};
}

const CatalogSnapshot* BoundCreateIndex::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

CatalogVersion BoundCreateIndex::required_catalog_version() const noexcept {
  return impl_ != nullptr && impl_->catalog != nullptr ? impl_->catalog->version()
                                                       : CatalogVersion{};
}

TableId BoundCreateIndex::table() const noexcept {
  return impl_ != nullptr ? impl_->table : TableId{};
}

RootPageId BoundCreateIndex::table_root_page() const noexcept {
  return impl_ != nullptr ? impl_->table_root_page : RootPageId{};
}

std::string_view BoundCreateIndex::index_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->index_name} : std::string_view{};
}

std::string_view BoundCreateIndex::table_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->table_name} : std::string_view{};
}

std::uint16_t BoundCreateIndex::database_index() const noexcept {
  const auto* const impl = impl_.get();
  return impl != nullptr ? impl->database_index : kMainDatabaseIndex;
}

std::string_view BoundCreateIndex::schema_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->schema_name} : std::string_view{};
}

bool BoundCreateIndex::unique() const noexcept { return impl_ != nullptr && impl_->unique; }

bool BoundCreateIndex::unique_not_null() const noexcept {
  return impl_ != nullptr && impl_->unique_not_null;
}

bool BoundCreateIndex::if_not_exists() const noexcept {
  return impl_ != nullptr && impl_->if_not_exists;
}

bool BoundCreateIndex::no_op() const noexcept { return impl_ != nullptr && impl_->no_op; }

std::string_view BoundCreateIndex::canonical_sql() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->canonical_sql} : std::string_view{};
}

std::span<const BoundCreateIndexTerm> BoundCreateIndex::terms() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCreateIndexTerm>{impl_->terms}
                          : std::span<const BoundCreateIndexTerm>{};
}

const BoundSelect* BoundCreateIndex::query_owner() const noexcept {
  return impl_ != nullptr && impl_->query_owner.has_value() ? &*impl_->query_owner : nullptr;
}

const BoundMutationTarget* BoundCreateIndex::virtual_target() const noexcept {
  return impl_ != nullptr && impl_->virtual_target.has_value() ? &*impl_->virtual_target : nullptr;
}

BoundAnalyze::BoundAnalyze(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

BoundAnalyze::BoundAnalyze(BoundAnalyze&&) noexcept = default;

BoundAnalyze& BoundAnalyze::operator=(BoundAnalyze&&) noexcept = default;

BoundAnalyze::~BoundAnalyze() = default;

bool BoundAnalyze::valid() const noexcept { return impl_ != nullptr; }

Utf8View BoundAnalyze::source() const noexcept {
  return impl_ != nullptr ? Utf8View{impl_->source} : Utf8View{};
}

const CatalogSnapshot* BoundAnalyze::catalog() const noexcept {
  return impl_ != nullptr ? impl_->catalog.get() : nullptr;
}

CatalogVersion BoundAnalyze::required_catalog_version() const noexcept {
  return impl_ != nullptr && impl_->catalog != nullptr ? impl_->catalog->version()
                                                       : CatalogVersion{};
}

BoundAnalyzeScope BoundAnalyze::scope() const noexcept {
  return impl_ != nullptr ? impl_->scope : BoundAnalyzeScope::kDatabase;
}

std::string_view BoundAnalyze::scope_name() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->scope_name} : std::string_view{};
}

std::optional<RootPageId> BoundAnalyze::stat1_root_page() const noexcept {
  return impl_ != nullptr ? impl_->stat1_root_page : std::nullopt;
}

std::span<const BoundAnalyzeIndex> BoundAnalyze::indexes() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAnalyzeIndex>{impl_->indexes}
                          : std::span<const BoundAnalyzeIndex>{};
}

std::span<const BoundAnalyzeTable> BoundAnalyze::tables() const noexcept {
  return impl_ != nullptr ? std::span<const BoundAnalyzeTable>{impl_->tables}
                          : std::span<const BoundAnalyzeTable>{};
}

const BoundSelect* BoundStatementQueryOwner(const BoundStatement& statement) noexcept {
  if (statement.valueless_by_exception()) {
    std::terminate();
  }
  if (const auto* select = std::get_if<BoundSelect>(&statement); select != nullptr) {
    return select;
  }
  if (const auto* insert = std::get_if<BoundInsert>(&statement); insert != nullptr) {
    return insert->query_owner();
  }
  if (const auto* update = std::get_if<BoundUpdate>(&statement); update != nullptr) {
    return update->query_owner();
  }
  if (const auto* deletion = std::get_if<BoundDelete>(&statement); deletion != nullptr) {
    return deletion->query_owner();
  }
  if (const auto* ctas = std::get_if<BoundCreateTableAsSelect>(&statement);
      ctas != nullptr && ctas->query.has_value()) {
    return &*ctas->query;
  }
  return nullptr;
}

BindStatementResult BindStatement(SyntaxTree tree, CatalogSnapshotPtr catalog,
                                  BindEnvironment environment, BindOptions options,
                                  const TriggerBindContext* trigger_context) {
  binder_detail::StatementBinder binder(std::move(tree), std::move(catalog), environment, options,
                                        trigger_context);
  BindStatementResult result = binder.RunStatement();
  if (!result.has_value()) {
    result.error().requires_schema_check = binder.requires_schema_check();
  }
  return result;
}

}  // namespace modern_sqlite
