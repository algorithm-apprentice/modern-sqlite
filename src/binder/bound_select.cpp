#include "statement_binder_internal.hpp"

namespace modern_sqlite {

namespace binder_detail {

BindFailure RecordBindFailure(BindErrorSlot& slot, BindError error) noexcept {
  slot.error = std::move(error);
  return BindFailure{};
}

BindFailure RecordBinderError(BindErrorSlot& slot, BindErrorCode code, SourceSpan span,
                              std::string_view detail) {
  slot.error = BindError{.code = code, .span = span, .detail = std::string{detail}};
  return BindFailure{};
}

BindFailure RecordBinderErrorOwned(BindErrorSlot& slot, BindErrorCode code, SourceSpan span,
                                   std::string detail) {
  slot.error = BindError{.code = code, .span = span, .detail = std::move(detail)};
  return BindFailure{};
}

BindFailure RecordValueBinderError(BindErrorSlot& slot, BindErrorCode code, SourceSpan span,
                                   std::string_view detail) {
  slot.error = BindError{
      .code = code,
      .span = span,
      .detail = std::string{detail},
      .value_requirement = true,
  };
  return BindFailure{};
}

BindFailure RecordValueBinderErrorOwned(BindErrorSlot& slot, BindErrorCode code, SourceSpan span,
                                        std::string detail) {
  slot.error = BindError{
      .code = code,
      .span = span,
      .detail = std::move(detail),
      .value_requirement = true,
  };
  return BindFailure{};
}

BindError TakeRecordedBindFailure(BindErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  if (slot.error.has_value()) {
    BindError out = std::move(*slot.error);
    slot.error.reset();
    return out;
  }
  return BindError{.code = BindErrorCode::InternalInvariant};
}

BindErrorCode CurrentBindErrorCode(const BindErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  return slot.error.has_value() ? slot.error->code : BindErrorCode::InternalInvariant;
}

bool CurrentBindErrorRequiresValue(const BindErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  return slot.error.has_value() && slot.error->value_requirement;
}

void MarkCurrentBindErrorValueRequirement(BindErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  if (slot.error.has_value()) {
    slot.error->value_requirement = true;
  }
}

std::optional<BoundExpressionId> OrdinaryExpressionChild(const BoundExpression& expression,
                                                         std::size_t index) noexcept {
  switch (BoundExpressionKindOf(expression)) {
    case BoundExpressionKind::Unary: {
      const auto* payload = std::get_if<BoundUnaryExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? std::optional{payload->operand} : std::nullopt;
    }
    case BoundExpressionKind::TruthTest: {
      const auto* payload = std::get_if<BoundTruthTestExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? std::optional{payload->operand} : std::nullopt;
    }
    case BoundExpressionKind::Likelihood: {
      const auto* payload = std::get_if<BoundLikelihoodExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? std::optional{payload->operand} : std::nullopt;
    }
    case BoundExpressionKind::Collate: {
      const auto* payload = std::get_if<BoundCollateExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? std::optional{payload->operand} : std::nullopt;
    }
    case BoundExpressionKind::Cast: {
      const auto* payload = std::get_if<BoundCastExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? std::optional{payload->operand} : std::nullopt;
    }
    case BoundExpressionKind::Affinity: {
      const auto* payload = std::get_if<BoundAffinityExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? std::optional{payload->operand} : std::nullopt;
    }
    case BoundExpressionKind::AliasReference: {
      const auto* payload = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? std::optional{payload->target} : std::nullopt;
    }
    case BoundExpressionKind::Binary: {
      const auto* payload = std::get_if<BoundBinaryExpression>(&expression.payload);
      if (payload == nullptr) {
        return std::nullopt;
      }
      if (index == 0U) {
        return payload->left;
      }
      return index == 1U ? std::optional{payload->right} : std::nullopt;
    }
    case BoundExpressionKind::Comparison: {
      const auto* payload = std::get_if<BoundComparisonExpression>(&expression.payload);
      if (payload == nullptr) {
        return std::nullopt;
      }
      if (index == 0U) {
        return payload->left;
      }
      return index == 1U ? std::optional{payload->right} : std::nullopt;
    }
    case BoundExpressionKind::In: {
      const auto* payload = std::get_if<BoundInExpression>(&expression.payload);
      if (payload == nullptr) {
        return std::nullopt;
      }
      if (index == 0U) {
        return payload->operand;
      }
      return index - 1U < payload->values.size() ? std::optional{payload->values[index - 1U]}
                                                 : std::nullopt;
    }
    case BoundExpressionKind::Between: {
      const auto* payload = std::get_if<BoundBetweenExpression>(&expression.payload);
      if (payload == nullptr) {
        return std::nullopt;
      }
      if (index == 0U) {
        return payload->operand;
      }
      if (index == 1U) {
        return payload->low;
      }
      return index == 2U ? std::optional{payload->high} : std::nullopt;
    }
    case BoundExpressionKind::Case: {
      const auto* payload = std::get_if<BoundCaseExpression>(&expression.payload);
      if (payload == nullptr) {
        return std::nullopt;
      }
      if (index == 0U) {
        return payload->base;
      }
      const std::size_t branch_slot = index - 1U;
      const std::size_t branch_index = branch_slot / 2U;
      if (branch_index < payload->branches.size()) {
        return (branch_slot % 2U == 0U) ? std::optional{payload->branches[branch_index].when}
                                        : std::optional{payload->branches[branch_index].then};
      }
      if (branch_slot == payload->branches.size() * 2U) {
        return payload->else_expression;
      }
      return std::nullopt;
    }
    case BoundExpressionKind::ScalarCall: {
      const auto* payload = std::get_if<BoundScalarCallExpression>(&expression.payload);
      return payload != nullptr && index < payload->arguments.size()
                 ? std::optional{payload->arguments[index]}
                 : std::nullopt;
    }
    case BoundExpressionKind::Coalesce: {
      const auto* payload = std::get_if<BoundCoalesceExpression>(&expression.payload);
      return payload != nullptr && index < payload->arguments.size()
                 ? std::optional{payload->arguments[index]}
                 : std::nullopt;
    }
    case BoundExpressionKind::Conditional: {
      const auto* payload = std::get_if<BoundConditionalExpression>(&expression.payload);
      return payload != nullptr && index < payload->arguments.size()
                 ? std::optional{payload->arguments[index]}
                 : std::nullopt;
    }
    case BoundExpressionKind::Raise: {
      const auto* payload = std::get_if<BoundRaiseExpression>(&expression.payload);
      return index == 0U && payload != nullptr ? payload->message : std::nullopt;
    }
    case BoundExpressionKind::Literal:
    case BoundExpressionKind::Column:
    case BoundExpressionKind::RowId:
    case BoundExpressionKind::Parameter:
    case BoundExpressionKind::AggregateCall:
    case BoundExpressionKind::WindowCall:
    case BoundExpressionKind::Subquery:
    case BoundExpressionKind::LiteralToken:
    case BoundExpressionKind::CurrentTime:
      return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace binder_detail

using binder_detail::BindErrorSlot;
using binder_detail::IsValueLiteralKind;
using binder_detail::LiteralTokenMatchesKind;
using binder_detail::MakeBindError;
using binder_detail::MakeValueBindError;
using binder_detail::MaterializeLiteralValue;
using binder_detail::NonnegativeIntegerLiteralValue;
using binder_detail::TakeRecordedBindFailure;

bool BoundLiteralTokenExpression::operator==(
    const BoundLiteralTokenExpression& other) const noexcept {
  if (kind != other.kind) {
    return false;
  }
  if (kind == LiteralKind::Integer) {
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
    return std::unexpected(MakeBindError(BindErrorCode::InternalInvariant, span,
                                         "literal token does not match its bound kind"));
  }
  BindErrorSlot error_slot{};
  auto materialized =
      MaterializeLiteralValue(error_slot, literal.kind, literal.token.bytes(), span, negative);
  if (!materialized.has_value()) {
    return std::unexpected(TakeRecordedBindFailure(error_slot));
  }
  return std::move(*materialized);
}

std::expected<void, BindError> ValidateDistinctAggregateArgumentCount(std::size_t argument_count,
                                                                      SourceSpan span) {
  if (argument_count != 1U) {
    return std::unexpected(
        MakeValueBindError(BindErrorCode::WrongFunctionArity, span,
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

std::optional<std::int32_t> BoundExpressionIntegerLiteralValue(
    std::span<const BoundExpression> expressions, BoundExpressionId id) noexcept {
  bool negative = false;
  while (id.value() < expressions.size()) {
    const BoundExpression& expression = expressions[id.value()];
    if (const auto* literal = std::get_if<BoundLiteralTokenExpression>(&expression.payload);
        literal != nullptr) {
      if (literal->kind != LiteralKind::Integer) {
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
        (unary->operation != BoundUnaryOperation::Positive &&
         unary->operation != BoundUnaryOperation::Negative) ||
        unary->operand >= id) {
      return std::nullopt;
    }
    negative = negative != (unary->operation == BoundUnaryOperation::Negative);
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
  return query.destination != BoundQueryDestination::Client && query.order_by.empty() &&
         BoundQueryHasSingleRowDemand(query, expressions) &&
         std::ranges::all_of(query.compound_operators, [](CompoundOperator operation) {
           return operation == CompoundOperator::Union || operation == CompoundOperator::UnionAll;
         });
}

bool BoundQueryRequiresResultValues(const BoundQuery& query,
                                    std::span<const BoundExpression> expressions) noexcept {
  const bool compares_rows = std::ranges::any_of(
      query.compound_operators,
      [](CompoundOperator operation) { return operation != CompoundOperator::UnionAll; });
  return query.destination != BoundQueryDestination::Exists ||
         (compares_rows && !BoundQueryCanOmitSetComparisons(query, expressions));
}

bool BoundValuesGenerateOnlyFirstRow(const BoundQuery& query,
                                     BoundValuesEvaluationSchedule schedule,
                                     std::span<const BoundValuesChunk> chunks) noexcept {
  return (query.destination == BoundQueryDestination::Scalar ||
          query.destination == BoundQueryDestination::Exists) &&
         query.core_count == 1U && schedule == BoundValuesEvaluationSchedule::ConsumerFiltered &&
         std::ranges::all_of(chunks, [](const BoundValuesChunk& chunk) {
           return chunk.schedule == BoundValuesEvaluationSchedule::ConsumerFiltered;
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
             [](CompoundOperator operation) { return operation != CompoundOperator::UnionAll; }) &&
         std::ranges::any_of(query.order_by,
                             [](const BoundOrderingTerm& term) { return term.explicit_collation; });
}

bool BoundCompoundRequiresMerge(CompoundOperator operation, bool ordered, bool limit_one) noexcept {
  return ordered || (operation != CompoundOperator::UnionAll &&
                     (operation != CompoundOperator::Union || !limit_one));
}

std::optional<std::size_t> BoundCompoundSplit(std::span<const CompoundOperator> operations,
                                              bool merge) noexcept {
  if (operations.empty()) {
    return std::nullopt;
  }
  const CompoundOperator operation = operations.back();
  constexpr std::size_t kMinimumBalancedInputs = 4;
  std::size_t inputs = 1;
  if (merge && (operation == CompoundOperator::UnionAll || operation == CompoundOperator::Union)) {
    for (std::size_t index = operations.size(); index != 0U && operations[index - 1U] == operation;
         --index) {
      ++inputs;
    }
  }
  return inputs < kMinimumBalancedInputs ? operations.size()
                                         : operations.size() + 1U - (inputs + 1U) / 2U;
}

static_assert(std::variant_size_v<BoundExpressionPayload> == 25U);
static_assert(std::is_same_v<
              std::variant_alternative_t<static_cast<std::size_t>(BoundExpressionKind::Affinity),
                                         BoundExpressionPayload>,
              BoundAffinityExpression>);

std::string_view BoundExpressionKindName(BoundExpressionKind kind) noexcept {
  switch (kind) {
    case BoundExpressionKind::Literal:
      return "literal";
    case BoundExpressionKind::LiteralToken:
      return "literal_token";
    case BoundExpressionKind::Column:
      return "column";
    case BoundExpressionKind::RowId:
      return "rowid";
    case BoundExpressionKind::Parameter:
      return "parameter";
    case BoundExpressionKind::Unary:
      return "unary";
    case BoundExpressionKind::Binary:
      return "binary";
    case BoundExpressionKind::Comparison:
      return "comparison";
    case BoundExpressionKind::TruthTest:
      return "truth_test";
    case BoundExpressionKind::AliasReference:
      return "alias_reference";
    case BoundExpressionKind::ScalarCall:
      return "scalar_call";
    case BoundExpressionKind::AggregateCall:
      return "aggregate_call";
    case BoundExpressionKind::WindowCall:
      return "window_call";
    case BoundExpressionKind::Subquery:
      return "subquery";
    case BoundExpressionKind::In:
      return "in";
    case BoundExpressionKind::Coalesce:
      return "coalesce";
    case BoundExpressionKind::Conditional:
      return "conditional";
    case BoundExpressionKind::Likelihood:
      return "likelihood";
    case BoundExpressionKind::Collate:
      return "collate";
    case BoundExpressionKind::Cast:
      return "cast";
    case BoundExpressionKind::Between:
      return "between";
    case BoundExpressionKind::Case:
      return "case";
    case BoundExpressionKind::CurrentTime:
      return "current_time";
    case BoundExpressionKind::Raise:
      return "raise";
    case BoundExpressionKind::Affinity:
      return "affinity";
  }
  return "unknown";
}

std::string_view BindErrorCodeName(BindErrorCode code) noexcept {
  switch (code) {
    case BindErrorCode::InvalidInput:
      return "invalid_input";
    case BindErrorCode::UnsupportedFeature:
      return "unsupported_feature";
    case BindErrorCode::NoSuchTable:
      return "no_such_table";
    case BindErrorCode::NoSuchColumn:
      return "no_such_column";
    case BindErrorCode::AmbiguousColumn:
      return "ambiguous_column";
    case BindErrorCode::NoTablesSpecified:
      return "no_tables_specified";
    case BindErrorCode::NoSuchFunction:
      return "no_such_function";
    case BindErrorCode::WrongFunctionArity:
      return "wrong_function_arity";
    case BindErrorCode::AggregateMisuse:
      return "aggregate_misuse";
    case BindErrorCode::HavingWithoutAggregate:
      return "having_without_aggregate";
    case BindErrorCode::NoSuchCollation:
      return "no_such_collation";
    case BindErrorCode::OrderByTermOutOfRange:
      return "order_by_term_out_of_range";
    case BindErrorCode::GroupByTermOutOfRange:
      return "group_by_term_out_of_range";
    case BindErrorCode::CompoundOrderByTerm:
      return "compound_order_by_term";
    case BindErrorCode::CompoundColumnCount:
      return "compound_column_count";
    case BindErrorCode::ValuesColumnCount:
      return "values_column_count";
    case BindErrorCode::InvalidLiteral:
      return "invalid_literal";
    case BindErrorCode::InvalidDefault:
      return "invalid_default";
    case BindErrorCode::InvalidVariableNumber:
      return "invalid_variable_number";
    case BindErrorCode::ParameterLimitExceeded:
      return "parameter_limit_exceeded";
    case BindErrorCode::FunctionArgumentLimitExceeded:
      return "function_argument_limit_exceeded";
    case BindErrorCode::AggregateTermLimitExceeded:
      return "aggregate_term_limit_exceeded";
    case BindErrorCode::ResultColumnLimitExceeded:
      return "result_column_limit_exceeded";
    case BindErrorCode::ColumnCountMismatch:
      return "column_count_mismatch";
    case BindErrorCode::DuplicateColumn:
      return "duplicate_column";
    case BindErrorCode::TableAlreadyExists:
      return "table_already_exists";
    case BindErrorCode::IndexAlreadyExists:
      return "index_already_exists";
    case BindErrorCode::ViewAlreadyExists:
      return "view_already_exists";
    case BindErrorCode::TriggerAlreadyExists:
      return "trigger_already_exists";
    case BindErrorCode::NoSuchIndex:
      return "no_such_index";
    case BindErrorCode::NoSuchView:
      return "no_such_view";
    case BindErrorCode::NoSuchTrigger:
      return "no_such_trigger";
    case BindErrorCode::ObjectNameReserved:
      return "object_name_reserved";
    case BindErrorCode::IndexedTableUnsupported:
      return "indexed_table_unsupported";
    case BindErrorCode::JoinConditionScope:
      return "join_condition_scope";
    case BindErrorCode::ExpressionDepthExceeded:
      return "expression_depth_exceeded";
    case BindErrorCode::InternalInvariant:
      return "internal_invariant";
  }
  return "unknown";
}

ErrorCode BindError::base_error_code() const noexcept {
  switch (code) {
    case BindErrorCode::InvalidInput:
      return ErrorCode::Misuse;
    case BindErrorCode::ParameterLimitExceeded:
    case BindErrorCode::AggregateTermLimitExceeded:
    case BindErrorCode::ResultColumnLimitExceeded:
      return ErrorCode::TooLarge;
    case BindErrorCode::OrderByTermOutOfRange:
    case BindErrorCode::GroupByTermOutOfRange:
    case BindErrorCode::CompoundOrderByTerm:
    case BindErrorCode::CompoundColumnCount:
    case BindErrorCode::ValuesColumnCount:
      return ErrorCode::Generic;
    case BindErrorCode::IndexedTableUnsupported:
      return ErrorCode::Protocol;
    case BindErrorCode::InternalInvariant:
      return ErrorCode::Internal;
    case BindErrorCode::UnsupportedFeature:
    case BindErrorCode::NoSuchTable:
    case BindErrorCode::NoSuchColumn:
    case BindErrorCode::AmbiguousColumn:
    case BindErrorCode::JoinConditionScope:
    case BindErrorCode::ExpressionDepthExceeded:
    case BindErrorCode::NoTablesSpecified:
    case BindErrorCode::NoSuchFunction:
    case BindErrorCode::WrongFunctionArity:
    case BindErrorCode::FunctionArgumentLimitExceeded:
    case BindErrorCode::AggregateMisuse:
    case BindErrorCode::HavingWithoutAggregate:
    case BindErrorCode::NoSuchCollation:
    case BindErrorCode::InvalidLiteral:
    case BindErrorCode::InvalidDefault:
    case BindErrorCode::InvalidVariableNumber:
    case BindErrorCode::ColumnCountMismatch:
    case BindErrorCode::DuplicateColumn:
    case BindErrorCode::TableAlreadyExists:
    case BindErrorCode::IndexAlreadyExists:
    case BindErrorCode::ViewAlreadyExists:
    case BindErrorCode::TriggerAlreadyExists:
    case BindErrorCode::NoSuchIndex:
    case BindErrorCode::NoSuchView:
    case BindErrorCode::NoSuchTrigger:
    case BindErrorCode::ObjectNameReserved:
      return ErrorCode::Generic;
  }
  return ErrorCode::Internal;
}

BindEnvironment BindEnvironment::Core() noexcept {
  static const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  return BindEnvironment{CoreFunctionRegistry(), collations, 0, nullptr};
}

BoundSelect::RecycledStorage::RecycledStorage() noexcept = default;

BoundSelect::RecycledStorage::RecycledStorage(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

BoundSelect::RecycledStorage::RecycledStorage(RecycledStorage&&) noexcept = default;

BoundSelect::RecycledStorage& BoundSelect::RecycledStorage::operator=(RecycledStorage&&) noexcept =
    default;

BoundSelect::RecycledStorage::~RecycledStorage() = default;

void BoundSelect::RecycledStorage::Reset() noexcept { impl_.reset(); }

BoundSelect::BoundSelect(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {
  if (impl_ != nullptr) {
    impl_->RefreshHotSpans();
    hot_spans_ = &impl_->hot_spans;
  }
}

BoundSelect::BoundSelect(BoundSelect&& other) noexcept
    : impl_(std::move(other.impl_)), hot_spans_(std::exchange(other.hot_spans_, &kEmptyHotSpans)) {}

BoundSelect& BoundSelect::operator=(BoundSelect&& other) noexcept {
  if (this != &other) {
    impl_ = std::move(other.impl_);
    hot_spans_ = std::exchange(other.hot_spans_, &kEmptyHotSpans);
  }
  return *this;
}

BoundSelect::~BoundSelect() = default;

void BoundSelect::Impl::ResetForPool(SyntaxTree::RecycledStorage* syntax_storage) noexcept {
  if (pooled_reset_) {
    if (syntax.has_value() && syntax_storage != nullptr) {
      std::move(*syntax).ReleaseStorageForReuse(*syntax_storage);
    }
    syntax.reset();
    return;
  }
  const auto trim_vec = [](auto& vec, std::size_t max_cap) noexcept {
    const std::size_t cap = vec.capacity();
    if (cap == 0U) [[likely]] {
      return;
    }
    vec.clear();
    if (cap > max_cap) [[unlikely]] {
      std::remove_reference_t<decltype(vec)>{}.swap(vec);
    }
  };
  const auto push_slot = [](auto& slots, std::size_t& count, auto& src,
                            std::size_t max_cap) noexcept -> bool {
    if (count < slots.size() && src.capacity() > 0U && src.capacity() <= max_cap) {
      src.clear();
      slots[count++] = std::move(src);
      return true;
    }
    return false;
  };
  if (syntax.has_value() && syntax_storage != nullptr) {
    std::move(*syntax).ReleaseStorageForReuse(*syntax_storage);
  }
  syntax.reset();
  catalog.reset();
  registration_generation = 0U;
  inline_source_strings_used_ = 0U;
  if (!owned_source_strings.empty()) {
    owned_source_strings.clear();
  }
  source_columns.clear_and_trim(64U);
  collations.clear_and_trim(16U);
  trim_vec(functions, 32U);
  trim_vec(parameters, 32U);
  expressions.clear_and_trim(128U);
  expression_origins.clear_and_trim(128U);
  trim_vec(native_values_generation_roots, 16U);
  trim_vec(registered_collations, 16U);
  core_registered_collations = {};
  aggregate_functions.clear_and_trim(16U);
  for (BoundAggregateInvocation& inv : aggregate_invocations) {
    push_slot(recycled_expr_id_vecs, recycled_expr_id_vecs_count, inv.arguments, 16U);
  }
  aggregate_invocations.clear_and_trim(32U);
  for (BoundQueryCore& core : query_cores) {
    if (auto* sel = std::get_if<BoundSelectCore>(&core); sel != nullptr) {
      push_slot(recycled_result_columns, recycled_result_columns_count, sel->result_columns, 32U);
      push_slot(recycled_table_sources, recycled_table_sources_count, sel->table_sources, 16U);
      if (sel->aggregate.has_value()) {
        if (recycled_group_by.capacity() == 0U && sel->aggregate->group_by.capacity() > 0U &&
            sel->aggregate->group_by.capacity() <= 16U) {
          sel->aggregate->group_by.clear();
          recycled_group_by = std::move(sel->aggregate->group_by);
        }
        if (recycled_agg_invocations.capacity() == 0U &&
            sel->aggregate->invocations.capacity() > 0U &&
            sel->aggregate->invocations.capacity() <= 16U) {
          sel->aggregate->invocations.clear();
          recycled_agg_invocations = std::move(sel->aggregate->invocations);
        }
        push_slot(recycled_expr_id_vecs, recycled_expr_id_vecs_count, sel->aggregate->source_leaves,
                  16U);
        push_slot(recycled_expr_id_vecs, recycled_expr_id_vecs_count,
                  sel->aggregate->representative_leaves, 16U);
      }
    }
  }
  query_cores.clear_and_trim(16U);
  root_query.id = BoundQueryId{0};
  root_query.parent.reset();
  root_query.destination = BoundQueryDestination::Client;
  trim_vec(root_query.captures, 16U);
  root_query.core_begin = 0U;
  root_query.core_count = 0U;
  trim_vec(root_query.compound_operators, 8U);
  trim_vec(root_query.compound_collations, 8U);
  trim_vec(root_query.output_columns, 32U);
  trim_vec(root_query.order_by, 16U);
  root_query.limit.reset();
  root_query.recursive.reset();
  root_query.window.reset();
  root_query.references_outer_trigger_row = false;
  root_query.elided = false;
  root_query.decorrelation_helper = false;
  root_query.decorrelated.reset();
  for (BoundQuery& nested : nested_queries) {
    push_slot(recycled_result_columns, recycled_result_columns_count, nested.output_columns, 32U);
  }
  nested_queries.clear_and_trim(8U);
  if (!push_slot(recycled_result_columns, recycled_result_columns_count, result_columns, 32U)) {
    trim_vec(result_columns, 32U);
  }
  if (!push_slot(recycled_result_definitions, recycled_result_definitions_count, result_definitions,
                 32U)) {
    trim_vec(result_definitions, 32U);
  }
  trim_vec(recycled_query_source_preparations, 4U);
  trim_vec(non_catalog_column_meta, 32U);
  trim_vec(recycled_pending_aggregates, 16U);
  if (recycled_cte_state.has_value()) {
    recycled_cte_state->scopes.clear_and_trim(4U);
    recycled_cte_state->expanding.clear_and_trim(8U);
    recycled_cte_state->prep_stack.clear_and_trim(8U);
    trim_vec(recycled_cte_state->recursive_tables, 4U);
  }
  where.reset();
  max_scalar_arg_count = 0U;
  max_aggregate_arg_count = 0U;
  hot_spans = {};
  pooled_reset_ = true;
}

BoundSelect::RecycledStorage BoundSelect::ReleaseStorageForReuse(
    SyntaxTree::RecycledStorage* syntax_storage) && noexcept {
  hot_spans_ = &kEmptyHotSpans;
  if (impl_ != nullptr) {
    impl_->ResetForPool(syntax_storage);
  }
  return RecycledStorage{std::move(impl_)};
}

Utf8View BoundSelect::source() const noexcept {
  return impl_ != nullptr && impl_->syntax.has_value() ? impl_->syntax->source() : Utf8View{};
}

std::expected<bool, BindError> NativeBoundExpressionsEquivalent(const BoundSelect& owner,
                                                                BoundExpressionId left_id,
                                                                BoundExpressionId right_id) {
  if (owner.impl_ == nullptr) {
    return std::unexpected(
        MakeBindError(BindErrorCode::InvalidInput, {},
                      "native comparison requires a valid owner and expressions"));
  }
  auto valid = owner.impl_->ValidateNativeComparisonOperands(left_id, right_id);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  BindErrorSlot error_slot{};
  auto equivalent =
      owner.impl_->NativeComparison(error_slot).NativeExpressionsEquivalent(left_id, right_id);
  if (!equivalent.has_value()) {
    return std::unexpected(TakeRecordedBindFailure(error_slot));
  }
  return *equivalent;
}

std::expected<bool, BindError> NativeBoundExpressionMatchesInteger(const BoundSelect& owner,
                                                                   BoundExpressionId id,
                                                                   std::int32_t value) {
  if (owner.impl_ == nullptr) {
    return std::unexpected(
        MakeBindError(BindErrorCode::InvalidInput, {},
                      "native comparison requires a valid owner and expressions"));
  }
  auto valid = owner.impl_->ValidateNativeComparisonOperands(id, id);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  BindErrorSlot error_slot{};
  auto matched =
      owner.impl_->NativeComparison(error_slot).NativeExpressionMatchesInteger(id, value);
  if (!matched.has_value()) {
    return std::unexpected(TakeRecordedBindFailure(error_slot));
  }
  return *matched;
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

std::span<const std::string> BoundSelect::registered_collations() const noexcept {
  if (impl_ == nullptr) {
    return {};
  }
  if (!impl_->core_registered_collations.empty()) {
    return impl_->core_registered_collations;
  }
  return std::span<const std::string>{impl_->registered_collations};
}

std::span<const BoundScalarFunction> BoundSelect::functions() const noexcept {
  return impl_ != nullptr ? std::span<const BoundScalarFunction>{impl_->functions}
                          : std::span<const BoundScalarFunction>{};
}

std::span<const BoundParameter> BoundSelect::parameters() const noexcept {
  return impl_ != nullptr ? std::span<const BoundParameter>{impl_->parameters}
                          : std::span<const BoundParameter>{};
}

std::span<const BoundValuesGenerationRoot> BoundSelect::native_values_generation_roots()
    const noexcept {
  return impl_ != nullptr
             ? std::span<const BoundValuesGenerationRoot>{impl_->native_values_generation_roots}
             : std::span<const BoundValuesGenerationRoot>{};
}

void BoundSelect::MaskColumnExpressionToNull(BoundExpressionId id) noexcept {
  if (impl_ == nullptr || id.value() >= impl_->expressions.size()) {
    return;
  }
  BoundExpression& expr = impl_->expressions[id.value()];
  expr.payload = BoundLiteralExpression{};
  expr.properties.affinity = TypeAffinity::None;
  expr.properties.truth_hint = BoundTruthHint::None;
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

std::size_t BoundSelect::max_scalar_arg_count() const noexcept {
  return impl_ != nullptr ? impl_->max_scalar_arg_count : 0U;
}

std::size_t BoundSelect::max_aggregate_arg_count() const noexcept {
  return impl_ != nullptr ? impl_->max_aggregate_arg_count : 0U;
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

BindSelectResult BindSelectStatementReusing(BoundSelect::RecycledStorage& storage, SyntaxTree tree,
                                            CatalogSnapshotPtr catalog, BindEnvironment environment,
                                            BindOptions options) {
  std::unique_ptr<BoundSelect::Impl> recycled = std::move(storage.impl_);
  binder_detail::StatementBinder binder(std::move(tree), std::move(catalog), environment, options,
                                        nullptr, std::move(recycled));
  BindSelectResult result = binder.RunSelect();
  if (!result.has_value()) {
    result.error().requires_schema_check = binder.requires_schema_check();
    storage.impl_ = binder.TakeOwnedImplForPool();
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

std::span<const BoundSourceColumn> BoundInsert::source_columns() const noexcept {
  return impl_ != nullptr ? MutationQueryOwner(*impl_).source_columns()
                          : std::span<const BoundSourceColumn>{};
}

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
  return impl_ != nullptr ? impl_->conflict : ConflictAction::Default;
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

std::span<const BoundUpsertClause> BoundInsert::upserts() const noexcept {
  return impl_ != nullptr ? std::span<const BoundUpsertClause>{impl_->upserts}
                          : std::span<const BoundUpsertClause>{};
}

std::optional<BoundSourceId> BoundInsert::target_source_id() const noexcept {
  return impl_ != nullptr ? impl_->target_source_id : std::nullopt;
}

std::size_t BoundInsert::target_source_column_begin() const noexcept {
  return impl_ != nullptr ? impl_->target_source_column_begin : 0U;
}

std::optional<BoundSourceId> BoundInsert::excluded_source_id() const noexcept {
  return impl_ != nullptr ? impl_->excluded_source_id : std::nullopt;
}

std::size_t BoundInsert::excluded_source_column_begin() const noexcept {
  return impl_ != nullptr ? impl_->excluded_source_column_begin : 0U;
}

void BoundInsert::IgnoreUpsertAssignment(BoundUpsertAssignmentRef ref) noexcept {
  if (impl_ == nullptr || ref.clause_index >= impl_->upserts.size()) {
    return;
  }
  BoundUpsertClause& clause = impl_->upserts[ref.clause_index];
  if (ref.assignment_index >= clause.assignments.size()) {
    return;
  }
  clause.assignments[ref.assignment_index].effective = false;
  clause.changes_rowid = std::ranges::any_of(
      clause.assignments,
      [](const BoundUpdateAssignment& a) noexcept { return a.effective && a.target.rowid; });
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
  return impl_ != nullptr ? impl_->conflict : ConflictAction::Default;
}

std::span<const BoundUpdateAssignment> BoundUpdate::assignments() const noexcept {
  return impl_ != nullptr ? std::span<const BoundUpdateAssignment>{impl_->assignments}
                          : std::span<const BoundUpdateAssignment>{};
}

void BoundUpdate::IgnoreAssignment(std::size_t index) noexcept {
  if (impl_ == nullptr || index >= impl_->assignments.size()) {
    return;
  }
  impl_->assignments[index].effective = false;
  impl_->changes_rowid = std::ranges::any_of(
      impl_->assignments,
      [](const BoundUpdateAssignment& a) noexcept { return a.effective && a.target.rowid; });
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

bool BoundCreateTable::without_rowid() const noexcept {
  return impl_ != nullptr && impl_->without_rowid;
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

std::span<const BoundCreateIndexTerm> BoundCreateIndex::suffix_terms() const noexcept {
  return impl_ != nullptr ? std::span<const BoundCreateIndexTerm>{impl_->suffix_terms.data(),
                                                                  impl_->suffix_terms.size()}
                          : std::span<const BoundCreateIndexTerm>{};
}

bool BoundCreateIndex::without_rowid() const noexcept {
  return impl_ != nullptr && impl_->without_rowid;
}

const BoundSelect* BoundCreateIndex::query_owner() const noexcept {
  return impl_ != nullptr && impl_->query_owner.has_value() ? &*impl_->query_owner : nullptr;
}

const BoundMutationTarget* BoundCreateIndex::virtual_target() const noexcept {
  return impl_ != nullptr && impl_->virtual_target.has_value() ? &*impl_->virtual_target : nullptr;
}

std::optional<BoundExpressionId> BoundCreateIndex::partial_predicate() const noexcept {
  return impl_ != nullptr ? impl_->partial_predicate : std::nullopt;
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
  return impl_ != nullptr ? impl_->scope : BoundAnalyzeScope::Database;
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
    return nullptr;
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
