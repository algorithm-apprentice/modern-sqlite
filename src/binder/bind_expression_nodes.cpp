#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

StatementBinder::BindingStepResult StatementBinder::BeginMembershipBinding(
    BindingFrame& frame, const InExpression& membership, SourceSpan span) {
  if (syntax_normalization_.empty()) {
    return CompleteBinding(RejectExpression(BindErrorCode::InternalInvariant, span,
                                            "membership construction metadata is unavailable"));
  }
  frame.membership = syntax_normalization_[frame.syntax.value].membership;
  if (frame.membership == InSyntaxForm::EmptyDiscarded) {
    return CompleteBinding(AppendBooleanConstant(membership.negated, span, active_on_origin_));
  }
  frame.phase = BindingPhase::MembershipOperand;
  BindScope operand_scope = frame.scope;
  if (frame.membership == InSyntaxForm::EmptyPreserved) {
    operand_scope.requires_value = false;
  }
  return DescendBinding(membership.operand, operand_scope);
}

bool StatementBinder::HasWildcardArgument(const FunctionCallExpression& call) const {
  return std::ranges::any_of(call.arguments, [this](ExpressionId id) {
    return std::holds_alternative<WildcardExpression>(tree_.expression(id).payload);
  });
}

BindExpected<BoundExpressionId> StatementBinder::RejectAggregateMisuse(
    const AggregateFunction& function, SourceSpan span) const {
  return RejectExpression(BindErrorCode::AggregateMisuse, span,
                          "misuse of aggregate function " + std::string{function.name()} + "()");
}

StatementBinder::BindingStepResult StatementBinder::BeginFunctionBinding(
    BindingFrame& frame, const FunctionCallExpression& call, SourceSpan span) {
  auto part = FunctionNamePart(call.name);
  if (!part.has_value()) {
    return std::unexpected(part.error());
  }
  frame.name = std::move(*part);
  const std::string_view name = frame.name.value();
  if (call.over.has_value()) {
    return CompleteBinding(BindWindowFunctionCall(call, span, name, frame.scope));
  }
  const bool has_wildcard = HasWildcardArgument(call);
  const std::size_t argument_count = has_wildcard ? 0U : call.arguments.size();
  if (auto admitted = ValidateFunctionArgumentCount(argument_count, span, name);
      !admitted.has_value()) {
    return std::unexpected(admitted.error());
  }
  const FunctionCallMatch match = environment_.functions().ResolveCall(name, argument_count);
  if (match.aggregate != nullptr) {
    frame.scalar = nullptr;
    frame.aggregate = match.aggregate;
    return BeginAggregateBinding(frame, call, span, has_wildcard);
  }
  frame.scalar = match.scalar;
  if (frame.scalar != nullptr) {
    frame.phase = BindingPhase::ScalarArguments;
  } else if (frame.special = SelectSpecialScalar(name);
             frame.special == SpecialScalarKind::Coalesce ||
             frame.special == SpecialScalarKind::Conditional) {
    const bool valid =
        SpecialScalarAcceptsArgumentCount(frame.special, name, call.arguments.size());
    frame.phase = valid ? BindingPhase::LazyArguments : BindingPhase::InvalidArguments;
    frame.wrong_arity = true;
  } else if (frame.special == SpecialScalarKind::Likelihood) {
    if (!LikelihoodArgumentCountAccepted(call, name, has_wildcard)) {
      if (preparation_phase_ == ExpressionPreparationPhase::IncomingValues) {
        return CompleteBinding(WrongArity(call.name.span, name));
      }
      frame.phase = BindingPhase::InvalidArguments;
      frame.wrong_arity = true;
    } else {
      auto probability = LikelihoodProbability(call, name);
      if (frame.scope.purpose != BindingPurpose::Executable) {
        if (!probability.has_value()) {
          if (frame.scope.purpose == BindingPurpose::ComparisonNames) {
            comparison_names_->failed = true;
          } else {
            if (auto recorded = RecordOrdinaryNameDiagnostic(probability); !recorded.has_value()) {
              return std::unexpected(recorded.error());
            }
          }
        } else {
          frame.probability = *probability;
        }
        frame.phase = BindingPhase::LikelihoodArguments;
      } else if (!probability.has_value()) {
        return std::unexpected(probability.error());
      } else {
        frame.probability = *probability;
        frame.phase = BindingPhase::LikelihoodOperand;
        return DescendBinding(call.arguments.front(), frame.scope);
      }
    }
  } else if (const auto builtin_window = LookupBuiltinWindowFunction(name);
             builtin_window.has_value()) {
    if (has_wildcard || !BuiltinWindowFunctionAcceptsArity(*builtin_window, argument_count)) {
      return CompleteBinding(WrongArity(call.name.span, name));
    }
    return CompleteBinding(
        RejectExpression(BindErrorCode::AggregateMisuse, span,
                         "misuse of window function " + std::string{name} + "()"));
  } else {
    frame.phase = BindingPhase::InvalidArguments;
    frame.wrong_arity = FunctionNameExists(name) || AggregateFunctionNameExists(name) ||
                        frame.special != SpecialScalarKind::None;
  }
  if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
    auto diagnostic =
        frame.phase == BindingPhase::InvalidArguments
            ? RecordOrdinaryNameDiagnostic(frame.wrong_arity ? WrongArity(call.name.span, name)
                                                             : NoSuchFunction(call.name.span, name))
            : RecordOrdinaryNameDiagnostic(RejectScalarModifiers(call, span, name, argument_count));
    if (!diagnostic.has_value()) {
      return std::unexpected(diagnostic.error());
    }
  }
  if (has_wildcard && frame.phase != BindingPhase::LazyArguments) {
    return FinishFunctionBinding(frame, call, span);
  }
  frame.arguments.reserve(call.arguments.size());
  if (call.arguments.empty()) {
    return FinishFunctionBinding(frame, call, span);
  }
  return DescendBinding(call.arguments.front(), frame.scope);
}

StatementBinder::BindingStepResult StatementBinder::FinishFunctionBinding(
    BindingFrame& frame, const FunctionCallExpression& call, SourceSpan span) {
  if (frame.scope.purpose == BindingPurpose::OrdinaryNames && ordinary_names_->error.has_value()) {
    return BindingStep{SuppressedNameFailure{}};
  }
  if (frame.phase != BindingPhase::InvalidArguments &&
      frame.scope.purpose == BindingPurpose::ComparisonNames && !CanProduceBindingValue(frame)) {
    const std::size_t arguments = HasWildcardArgument(call) ? 0U : call.arguments.size();
    if (auto modifiers = RejectScalarModifiers(call, span, frame.name.value(), arguments);
        !modifiers.has_value()) {
      return std::unexpected(modifiers.error());
    }
    return CompleteNameBindingWithoutValue();
  }
  switch (frame.phase) {
    case BindingPhase::ScalarArguments:
      return CompleteBinding(
          FinishScalarCallBinding(*frame.scalar, call, span, std::move(frame.arguments)));
    case BindingPhase::LazyArguments:
      return CompleteBinding(FinishLazySpecialBinding(call, span, frame.name.value(), frame.special,
                                                      std::move(frame.arguments)));
    case BindingPhase::LikelihoodArguments:
      assert(!frame.arguments.empty());
      return CompleteBinding(FinishLikelihoodBinding(frame.syntax, call, span, frame.name.value(),
                                                     frame.arguments.front(), frame.probability));
    case BindingPhase::InvalidArguments: {
      {
        [[maybe_unused]] const auto discarded = std::move(frame.arguments);
      }
      return CompleteBinding(frame.wrong_arity
                                 ? WrongArity(call.name.span, frame.name.value())
                                 : NoSuchFunction(call.name.span, frame.name.value()));
    }
    default:
      return CompleteBinding(RejectExpression(BindErrorCode::InternalInvariant, span,
                                              "function binding continuation is invalid"));
  }
}

StatementBinder::BindingStepResult StatementBinder::NextMembershipValue(
    BindingFrame& frame, const InExpression& membership, SourceSpan span) {
  if (frame.next_argument == membership.values.size()) {
    if (!CanProduceBindingValue(frame)) {
      return CompleteNameBindingWithoutValue();
    }
    return CompleteBinding(FinishInBinding(membership, span, frame.membership, frame.left,
                                           std::move(frame.arguments)));
  }
  BindScope value_scope = frame.scope;
  if (frame.membership == InSyntaxForm::List && value_scope.on_origin.has_value()) {
    value_scope.on_origin = value_scope.on_origin->WithRetirementBlocked();
  }
  return DescendBinding(membership.values[frame.next_argument], value_scope);
}

BindExpected<BoundExpressionId> StatementBinder::BindUnsupportedExpression(ExpressionId id,
                                                                           BindScope) {
  return RejectExpression(BindErrorCode::UnsupportedFeature, tree_.expression(id).span,
                          "wildcard expressions are not supported here");
}

BindExpected<BoundExpressionId> StatementBinder::FinishInBinding(
    const InExpression& membership, SourceSpan span, InSyntaxForm form, BoundExpressionId operand,
    std::vector<BoundExpressionId> values) {
  if (values.size() == 1U) {
    if (const auto* subquery = std::get_if<BoundSubqueryExpression>(
            &impl_->expressions[values.front().value()].payload);
        subquery != nullptr &&
        Query(subquery->query).destination == BoundQueryDestination::Membership) {
      auto collation = SelectComparisonCollation(std::array{operand, values.front()}, span);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      auto properties = PropagatedExplicitProperties(std::array{operand});
      const ExpressionProperties rhs_properties = Properties(values.front());
      properties.contains_aggregate =
          properties.contains_aggregate || rhs_properties.contains_aggregate;
      properties.references_aggregate =
          properties.references_aggregate || rhs_properties.references_aggregate;
      properties.contains_window = properties.contains_window || rhs_properties.contains_window;
      return AppendExpression(
          span,
          BoundInExpression{
              .operand = operand,
              .values = {},
              .query = subquery->query,
              .affinity = SelectComparisonAffinity(Properties(operand).affinity,
                                                   Properties(values.front()).affinity),
              .collation = *collation,
              .rhs_is_constant = false,
              .negated = membership.negated,
          },
          properties, ExpressionFlagSource::Syntax);
    }
  }
  if (form == InSyntaxForm::EmptyPreserved) {
    auto value = AppendBooleanConstant(membership.negated, span, active_on_origin_);
    if (!value.has_value()) {
      return std::unexpected(value.error());
    }
    return AppendBoundBinary(
        membership.negated ? BoundBinaryOperation::LogicalOr : BoundBinaryOperation::LogicalAnd,
        *value, operand, span, ActiveConstruction());
  }
  if (form == InSyntaxForm::SingletonEquality) {
    auto positive = AppendBoundUnary(
        BoundUnaryOperation::Positive, values.front(),
        tree_.expression(membership.values.front()).span,
        ConstructionProperties{
            .has_subquery_flag = ConstructionHasSubquery(membership.values.front()),
            .has_function_flag = ConstructionHasFunction(membership.values.front()),
            .on_origin = active_on_origin_,
        });
    if (!positive.has_value()) {
      return std::unexpected(positive.error());
    }
    auto comparison =
        AppendBoundComparison(SqlComparison::Equal, operand, *positive, span, ActiveConstruction());
    if (!comparison.has_value() || !membership.negated) {
      return comparison;
    }
    return AppendBoundUnary(BoundUnaryOperation::LogicalNot, *comparison, span,
                            ActiveConstruction());
  }
  auto collation = SelectFunctionCollation(std::array{operand}, span);
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  auto properties = PropagatedExplicitProperties(std::array{operand});
  PropagateExplicitProperties(properties, PropagatedExplicitProperties(values));
  const bool constant = std::ranges::all_of(
      values, [this](BoundExpressionId value) { return IsConstantExpression(value); });
  return AppendExpression(span,
                          BoundInExpression{
                              .operand = operand,
                              .values = std::move(values),
                              .affinity = Properties(operand).affinity,
                              .collation = *collation,
                              .rhs_is_constant = constant,
                              .negated = membership.negated,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

std::optional<bool> StatementBinder::TruthLiteral(BoundExpressionId id) const noexcept {
  while (true) {
    const BoundExpression& expression = impl_->expressions[id.value()];
    if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
        literal != nullptr && literal->boolean_keyword) {
      return literal->value.integer_value().value_or(0) != 0;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&expression.payload);
        collate != nullptr) {
      id = collate->operand;
    } else if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
               alias != nullptr) {
      id = alias->target;
    } else {
      return std::nullopt;
    }
  }
}

bool StatementBinder::IsDirectNullLiteral(BoundExpressionId id) const noexcept {
  const BoundExpression& expression = impl_->expressions[id.value()];
  const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
  return literal != nullptr && literal->value.type() == SqlValueType::Null;
}

bool StatementBinder::IsParserFoldedNullTestOperand(ExpressionId id) const noexcept {
  while (true) {
    if (!syntax_normalization_.empty()) {
      const auto constant = syntax_normalization_[id.value].constant;
      if (constant == ParserConstant::FalseInteger || constant == ParserConstant::TrueInteger) {
        return true;
      }
    }
    const Expression& expression = tree_.expression(id);
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
    } else if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload);
               unary != nullptr &&
               (unary->op == UnaryOperator::Positive || unary->op == UnaryOperator::Negative)) {
      id = unary->operand;
    } else {
      const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      return literal != nullptr && IsValueLiteralKind(literal->kind) &&
             (literal->kind != LiteralKind::String || !SpanText(literal->token).starts_with('"'));
    }
  }
}

BindExpected<void> StatementBinder::RejectScalarModifiers(const FunctionCallExpression& call,
                                                          SourceSpan span, std::string_view name,
                                                          std::size_t argument_count) const {
  if (preparation_phase_ == ExpressionPreparationPhase::IncomingValues) {
    return {};
  }
  if (call.filter.has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::AggregateMisuse, span,
                    "FILTER may not be used with non-aggregate " + std::string{name} + "()"));
  }
  if (!call.order_by.empty() && argument_count != 0U) {
    return std::unexpected(
        BinderError(BindErrorCode::AggregateMisuse, span,
                    "ORDER BY may not be used with non-aggregate " + std::string{name} + "()"));
  }
  return {};
}

BindExpected<void> StatementBinder::ValidateFunctionArgumentCount(std::size_t count,
                                                                  SourceSpan span,
                                                                  std::string_view name) const {
  if (count > options_.maximum_function_arguments) {
    return std::unexpected(BinderError(BindErrorCode::FunctionArgumentLimitExceeded, span,
                                       "too many arguments on function " + std::string{name}));
  }
  return {};
}

BindExpected<DecodedNamePart> StatementBinder::FunctionNamePart(const QualifiedName& name) const {
  if (name.parts.size() == 1U) [[likely]] {
    const std::string_view raw = SpanText(name.parts.front());
    if (!IsQuotedToken(raw)) [[likely]] {
      return DecodedNamePart{.borrowed = raw, .owned = std::nullopt};
    }
  }
  auto parts = NameParts(name);
  if (!parts.has_value()) {
    return std::unexpected(parts.error());
  }
  if (parts->size() != 1U) {
    return std::unexpected(NoSuchFunctionError(name.span, SpanText(name.span)));
  }
  return std::move(parts->parts.front());
}

const ScalarFunction* StatementBinder::FindRegisteredScalar(const std::string_view& name,
                                                            std::size_t argument_count) const {
  return environment_.functions().FindScalar(name, argument_count);
}

const AggregateFunction* StatementBinder::FindRegisteredAggregate(
    const std::string_view& name, std::size_t argument_count) const {
  return environment_.functions().FindAggregate(name, argument_count);
}

BindExpected<BoundExpressionId> StatementBinder::FinishScalarCallBinding(
    const ScalarFunction& function, const FunctionCallExpression& call, const SourceSpan& span,
    std::vector<BoundExpressionId>&& arguments) {
  auto modifiers = RejectScalarModifiers(call, span, function.name(), arguments.size());
  if (!modifiers.has_value()) {
    return std::unexpected(modifiers.error());
  }
  const ExpressionProperties properties = PropagatedExplicitProperties(arguments);
  auto bound_function = InternFunction(function, span);
  if (!bound_function.has_value()) {
    return std::unexpected(bound_function.error());
  }
  auto collation = function.uses_collation() ? SelectFunctionCollation(arguments, span)
                                             : InternCollation("BINARY", span);
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  return AppendExpression(span,
                          BoundScalarCallExpression{
                              .function = *bound_function,
                              .collation = *collation,
                              .arguments = std::move(arguments),
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundExpressionId> StatementBinder::FinishLazySpecialBinding(
    const FunctionCallExpression& call, const SourceSpan& span, const std::string_view& name,
    SpecialScalarKind special, std::vector<BoundExpressionId>&& arguments) {
  auto modifiers = RejectScalarModifiers(call, span, name, call.arguments.size());
  if (!modifiers.has_value()) {
    return std::unexpected(modifiers.error());
  }
  const ExpressionProperties properties = PropagatedExplicitProperties(arguments);
  if (special == SpecialScalarKind::Coalesce) {
    return AppendExpression(span, BoundCoalesceExpression{.arguments = std::move(arguments)},
                            properties, ExpressionFlagSource::Syntax);
  }
  return AppendExpression(span, BoundConditionalExpression{.arguments = std::move(arguments)},
                          properties, ExpressionFlagSource::Syntax);
}

bool StatementBinder::LikelihoodArgumentCountAccepted(const FunctionCallExpression& call,
                                                      const std::string_view& name,
                                                      bool has_wildcard) const {
  const bool incoming = preparation_phase_ == ExpressionPreparationPhase::IncomingValues;
  const bool explicit_probability = NamesEqual(name, "likelihood");
  const std::size_t argument_count =
      (incoming || !explicit_probability) && has_wildcard ? 0U : call.arguments.size();
  return SpecialScalarAcceptsArgumentCount(SpecialScalarKind::Likelihood, name, argument_count);
}

BindExpected<std::optional<double>> StatementBinder::LikelihoodProbability(
    const FunctionCallExpression& call, const std::string_view& name) const {
  if (preparation_phase_ == ExpressionPreparationPhase::IncomingValues) {
    return std::optional<double>{};
  }
  if (!NamesEqual(name, "likelihood")) {
    return std::optional<double>{NamesEqual(name, "likely") ? 0.9375 : 0.0625};
  }
  auto probability = LikelihoodProbability(call.arguments[1]);
  if (!probability.has_value()) {
    return std::unexpected(probability.error());
  }
  return std::optional<double>{*probability};
}

BindExpected<BoundExpressionId> StatementBinder::FinishLikelihoodBinding(
    ExpressionId syntax, const FunctionCallExpression& call, const SourceSpan& span,
    const std::string_view& name, BoundExpressionId operand,
    const std::optional<double>& probability) {
  if (probability.has_value()) {
    auto modifiers = RejectScalarModifiers(call, span, name, call.arguments.size());
    if (!modifiers.has_value()) {
      return std::unexpected(modifiers.error());
    }
  }
  auto properties = PropagatedExplicitProperties(std::array{operand});
  if (!probability.has_value() && !syntax_normalization_.empty()) {
    const auto& explicit_collation = syntax_normalization_[syntax.value].explicit_collation;
    if (explicit_collation.has_value()) {
      auto collation = InternSyntaxCollation(*explicit_collation);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      properties.collation = *collation;
      properties.explicit_collation = true;
    }
  }
  return AppendExpression(span,
                          BoundLikelihoodExpression{
                              .operand = operand,
                              .probability = probability,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<double> StatementBinder::LikelihoodProbability(ExpressionId id) const {
  const Expression& expression = ParenthesesTransparentExpression(id);
  const auto* probability = std::get_if<LiteralExpression>(&expression.payload);
  if (probability == nullptr || probability->kind != LiteralKind::Real) {
    return InvalidLikelihoodProbability(tree_.expression(id).span);
  }
  auto validated = ValidateLiteralToken(*probability);
  if (!validated.has_value()) {
    return std::unexpected(validated.error());
  }
  const double parsed =
      internal::ParseSqliteReal(StripNumericUnderscores(SpanText(probability->token)));
  if (parsed < 0.0 || parsed > 1.0) {
    return InvalidLikelihoodProbability(expression.span);
  }
  return parsed;
}

BindExpected<BoundExpressionId> StatementBinder::NoSuchFunction(
    SourceSpan span, const std::string_view& name) const {
  return std::unexpected(NoSuchFunctionError(span, name));
}

BindFailure StatementBinder::NoSuchFunctionError(SourceSpan span,
                                                 const std::string_view& name) const {
  return BinderError(BindErrorCode::NoSuchFunction, span, "no such function: " + std::string{name});
}

bool StatementBinder::FunctionNameExists(const std::string_view& name) const noexcept {
  bool found = false;
  (void)environment_.functions().FindScalar(name, 0U, &found);
  return found;
}

bool StatementBinder::AggregateFunctionNameExists(const std::string_view& name) const noexcept {
  bool found = false;
  (void)environment_.functions().FindAggregate(name, 0U, &found);
  return found;
}

const Expression& StatementBinder::ParenthesesTransparentExpression(
    ExpressionId id) const noexcept {
  return UnparenthesizedExpression(tree_, id);
}

BindExpected<BoundExpressionId> StatementBinder::UnsupportedAggregate(SourceSpan span) const {
  return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, span,
                                     "aggregate functions are not supported"));
}

BindExpected<double> StatementBinder::InvalidLikelihoodProbability(SourceSpan span) const {
  return std::unexpected(
      BinderError(BindErrorCode::InvalidLiteral, span,
                  "second argument to likelihood() must be a constant between 0.0 and 1.0"));
}

BindExpected<BoundExpressionId> StatementBinder::WrongArity(SourceSpan span,
                                                            std::string_view name) const {
  return std::unexpected(
      BinderError(BindErrorCode::WrongFunctionArity, span,
                  "wrong number of arguments to function " + std::string{name} + "()"));
}

BindExpected<BoundCollationId> StatementBinder::InternSyntaxCollation(SourceSpan span) {
  auto name = Dequote(span);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  return InternCollation(*name, span);
}

std::optional<ExpressionId> StatementBinder::CaseChildSyntax(const CaseExpression& case_expr,
                                                             std::size_t index) noexcept {
  std::size_t slot = index;
  if (case_expr.base.has_value()) {
    if (slot == 0U) {
      return case_expr.base;
    }
    --slot;
  }
  const std::size_t branch_index = slot / 2U;
  if (branch_index < case_expr.branches.size()) {
    return (slot % 2U == 0U) ? std::optional{case_expr.branches[branch_index].when}
                             : std::optional{case_expr.branches[branch_index].then};
  }
  return slot == case_expr.branches.size() * 2U ? case_expr.else_expression : std::nullopt;
}

BindExpected<BoundExpressionId> StatementBinder::FinishCaseBinding(
    const CaseExpression& case_expr, SourceSpan span,
    std::vector<BoundExpressionId> bound_children) {
  const ExpressionProperties properties = PropagatedExplicitProperties(bound_children);
  if (!case_expr.base.has_value()) {
    return AppendExpression(span,
                            BoundConditionalExpression{.arguments = std::move(bound_children)},
                            properties, ExpressionFlagSource::Syntax);
  }
  const BoundExpressionId base = bound_children.front();
  std::vector<BoundCaseBranch> branches;
  branches.reserve(case_expr.branches.size());
  for (std::size_t index = 0; index < case_expr.branches.size(); ++index) {
    const BoundExpressionId when = bound_children[1U + index * 2U];
    const BoundExpressionId then = bound_children[1U + index * 2U + 1U];
    auto collation = SelectComparisonCollation(std::array{base, when}, span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    branches.push_back(BoundCaseBranch{
        .when = when,
        .then = then,
        .affinity = SelectComparisonAffinity(Properties(base).affinity, Properties(when).affinity),
        .collation = *collation,
    });
  }
  std::optional<BoundExpressionId> else_expr;
  if (case_expr.else_expression.has_value()) {
    else_expr = bound_children.back();
  }
  return AppendExpression(span,
                          BoundCaseExpression{
                              .base = base,
                              .branches = std::move(branches),
                              .else_expression = else_expr,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundExpressionId> StatementBinder::FinishNullTestBinding(
    const NullTestExpression& null_test, SourceSpan span, BoundExpressionId operand) {
  auto null_literal =
      AppendExpression(null_test.operator_span, BoundLiteralExpression{.value = SqlValue{}},
                       ExpressionProperties{}, ExpressionFlagSource::ExplicitProperties);
  if (!null_literal.has_value()) {
    return std::unexpected(null_literal.error());
  }
  BindExpected<BoundCollationId> collation = InternCollation("BINARY", span);
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  ExpressionProperties properties =
      PropagatedExplicitProperties(std::array{operand, *null_literal});
  if (IsParserFoldedNullTestOperand(null_test.operand)) {
    properties.truth_hint =
        null_test.negated ? BoundTruthHint::AlwaysTrue : BoundTruthHint::AlwaysFalse;
  }
  return AppendExpression(
      span,
      BoundComparisonExpression{
          .comparison = null_test.negated ? SqlComparison::IsNot : SqlComparison::Is,
          .affinity = TypeAffinity::None,
          .collation = *collation,
          .left = operand,
          .right = *null_literal,
      },
      properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundExpressionId> StatementBinder::FinishBetweenBinding(
    const BetweenExpression& between, SourceSpan span, BoundExpressionId operand,
    BoundExpressionId low, BoundExpressionId high) {
  auto low_collation = SelectComparisonCollation(std::array{operand, low}, span);
  if (!low_collation.has_value()) {
    return std::unexpected(low_collation.error());
  }
  auto high_collation = SelectComparisonCollation(std::array{operand, high}, span);
  if (!high_collation.has_value()) {
    return std::unexpected(high_collation.error());
  }
  const ExpressionProperties properties =
      PropagatedExplicitProperties(std::array{operand, low, high});
  return AppendExpression(span,
                          BoundBetweenExpression{
                              .operand = operand,
                              .low = low,
                              .high = high,
                              .low_affinity = SelectComparisonAffinity(Properties(operand).affinity,
                                                                       Properties(low).affinity),
                              .low_collation = *low_collation,
                              .high_affinity = SelectComparisonAffinity(
                                  Properties(operand).affinity, Properties(high).affinity),
                              .high_collation = *high_collation,
                              .negated = between.negated,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundExpressionId> StatementBinder::FinishCastBinding(const CastExpression& cast,
                                                                   SourceSpan span,
                                                                   BoundExpressionId operand) {
  const TypeAffinity affinity = DetermineTypeAffinity(SpanText(cast.type_name));
  CastTarget target = CastTarget::Numeric;
  switch (affinity) {
    case TypeAffinity::Integer:
      target = CastTarget::Integer;
      break;
    case TypeAffinity::Real:
      target = CastTarget::Real;
      break;
    case TypeAffinity::Text:
      target = CastTarget::Text;
      break;
    case TypeAffinity::Blob:
    case TypeAffinity::None:
      target = CastTarget::Blob;
      break;
    case TypeAffinity::Numeric:
      target = CastTarget::Numeric;
      break;
  }
  const ExpressionProperties operand_properties = Properties(operand);
  ExpressionProperties properties{};
  properties.affinity = affinity;
  properties.collation = operand_properties.collation;
  properties.explicit_collation = operand_properties.explicit_collation;
  properties.contains_aggregate = operand_properties.contains_aggregate;
  properties.references_aggregate = operand_properties.references_aggregate;
  properties.contains_window = operand_properties.contains_window;
  return AppendExpression(span,
                          BoundCastExpression{
                              .operand = operand,
                              .target = target,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundExpressionId> StatementBinder::FinishCollationBinding(
    const CollateExpression& collate, SourceSpan span, BoundExpressionId operand) {
  BindExpected<BoundCollationId> id = InternSyntaxCollation(collate.collation);
  if (!id.has_value()) {
    return std::unexpected(id.error());
  }
  ExpressionProperties properties = Properties(operand);
  properties.collation = *id;
  properties.explicit_collation = true;
  properties.truth_hint = BoundTruthHint::None;
  return AppendExpression(span,
                          BoundCollateExpression{
                              .operand = operand,
                              .collation = *id,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundFunctionId> StatementBinder::InternFunction(const ScalarFunction& function,
                                                              SourceSpan span) {
  for (std::size_t index = 0; index < impl_->functions.size(); ++index) {
    const BoundScalarFunction& existing = impl_->functions[index];
    if (NamesEqual(existing.name, function.name()) &&
        existing.deterministic == function.is_deterministic() &&
        existing.uses_collation == function.uses_collation() &&
        existing.is_builtin == function.is_builtin() &&
        existing.column_argument_use == function.column_argument_use()) {
      return BoundFunctionId{static_cast<std::uint32_t>(index)};
    }
  }
  if (impl_->functions.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound function ID overflow"));
  }
  const BoundFunctionId id{static_cast<std::uint32_t>(impl_->functions.size())};
  impl_->functions.push_back(BoundScalarFunction{
      .name = std::string{function.name()},
      .deterministic = function.is_deterministic(),
      .uses_collation = function.uses_collation(),
      .is_builtin = function.is_builtin(),
      .column_argument_use = function.column_argument_use(),
  });
  return id;
}

BindExpected<BoundAggregateFunctionId> StatementBinder::InternAggregateFunction(
    const AggregateFunction& function, SourceSpan span) {
  const BoundAggregateExtremumKind extremum = function.extremum_kind();
  const bool is_builtin = !function.is_custom();
  for (std::size_t index = 0; index < impl_->aggregate_functions.size(); ++index) {
    const BoundAggregateFunction& existing = impl_->aggregate_functions[index];
    if (NamesEqual(existing.name, function.name()) &&
        existing.deterministic == function.is_deterministic() &&
        existing.uses_collation == function.uses_collation() && existing.is_builtin == is_builtin &&
        existing.extremum == extremum) {
      return BoundAggregateFunctionId{static_cast<std::uint32_t>(index)};
    }
  }
  if (impl_->aggregate_functions.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "bound aggregate function ID overflow"));
  }
  const BoundAggregateFunctionId id{static_cast<std::uint32_t>(impl_->aggregate_functions.size())};
  if (impl_->aggregate_functions.capacity() == 0U) {
    impl_->aggregate_functions.reserve(4U);
  }
  impl_->aggregate_functions.push_back(BoundAggregateFunction{
      .name = std::string{function.name()},
      .deterministic = function.is_deterministic(),
      .uses_collation = function.uses_collation(),
      .is_builtin = is_builtin,
      .extremum = extremum,
  });
  return id;
}

const Collation* StatementBinder::FindRegisteredCollation(std::string_view name) const noexcept {
  for (const Collation* collation : environment_.collations()) {
    if (collation != nullptr && NamesEqual(collation->name(), name)) {
      return collation;
    }
  }
  return nullptr;
}

BindExpected<BoundExpressionId> StatementBinder::FinishRaiseBinding(
    const RaiseExpression& raise, SourceSpan span, std::optional<BoundExpressionId> message) {
  ExpressionProperties properties;
  if (message.has_value()) {
    const ExpressionProperties child_props = Properties(*message);
    properties.has_subquery_flag = child_props.has_subquery_flag;
    properties.has_function_flag = child_props.has_function_flag;
    properties.contains_aggregate = child_props.contains_aggregate;
    properties.references_aggregate = child_props.references_aggregate;
    properties.contains_window = child_props.contains_window;
  }
  return AppendExpression(span,
                          BoundRaiseExpression{
                              .action = raise.action,
                              .message = message,
                          },
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundCollationId> StatementBinder::SelectFunctionCollation(
    std::span<const BoundExpressionId> arguments, SourceSpan span) {
  for (const BoundExpressionId argument : arguments) {
    const ExpressionProperties properties = Properties(argument);
    if (properties.collation.has_value()) {
      BindExpected<void> required = RequireCollation(*properties.collation, span);
      if (!required.has_value()) {
        return std::unexpected(required.error());
      }
      return *properties.collation;
    }
  }
  return InternCollation("BINARY", span);
}

}  // namespace modern_sqlite::binder_detail
