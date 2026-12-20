#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

void StatementBinder::AppendValuesTypeInfoRange(ValuesTypeInfoRange& target,
                                                ValuesTypeInfoRange added) noexcept {
  if (added.first == kNoValuesTypeInfoWork) {
    return;
  }
  auto& work = EnsureCold().values_type_info_work;
  assert(added.first < work.size());
  assert(added.last < work.size());
  if (target.first == kNoValuesTypeInfoWork) {
    target = added;
    return;
  }
  assert(target.last < work.size());
  assert(work[target.last].next == kNoValuesTypeInfoWork);
  work[target.last].next = added.first;
  target.last = added.last;
}

CteBinderState& StatementBinder::EnsureCte() {
  if (!cte_.has_value()) {
    if (impl_->recycled_cte_state.has_value()) {
      cte_ = std::move(impl_->recycled_cte_state);
      cte_->scopes.clear();
      cte_->expanding.clear();
      cte_->prep_stack.clear();
      cte_->recursive_tables.clear();
    } else {
      cte_.emplace();
    }
  }
  return *cte_;
}

BindExpected<void> StatementBinder::AssignParameter(const ParameterOccurrence& occurrence,
                                                    ParameterAssignmentState& assignment) {
  auto& named_slots = assignment.named_slots;
  auto& maximum_slot = assignment.maximum_slot;
  const std::string_view token = SpanText(occurrence.span);
  std::size_t slot = 0;
  std::optional<std::string> name;
  if (token == "?") {
    if (maximum_slot >= options_.maximum_parameters) {
      return std::unexpected(BinderError(BindErrorCode::ParameterLimitExceeded, occurrence.span,
                                         "too many SQL variables"));
    }
    slot = maximum_slot + 1U;
  } else if (token.size() > 1U && token.front() == '?') {
    std::uint64_t parsed = 0;
    const auto conversion =
        std::from_chars(token.data() + 1, token.data() + token.size(), parsed, 10);
    if (conversion.ec != std::errc{} || conversion.ptr != token.data() + token.size() ||
        parsed == 0U || parsed > options_.maximum_parameters) {
      return std::unexpected(BinderError(BindErrorCode::InvalidVariableNumber, occurrence.span,
                                         "variable number must be between ?1 and ?" +
                                             std::to_string(options_.maximum_parameters)));
    }
    slot = static_cast<std::size_t>(parsed);
    name = std::string{token};
  } else {
    {
      const std::string probe{token};
      if (named_slots.has_value()) {
        const auto existing = named_slots->find(probe);
        if (existing != named_slots->end()) {
          slot = existing->second;
        }
      }
    }
    if (slot == 0) {
      if (maximum_slot >= options_.maximum_parameters) {
        return std::unexpected(BinderError(BindErrorCode::ParameterLimitExceeded, occurrence.span,
                                           "too many SQL variables"));
      }
      slot = maximum_slot + 1U;
      if (!named_slots.has_value()) {
        named_slots.emplace();
      }
      named_slots->emplace(std::string{token}, slot);
    }
    name = std::string{token};
  }

  maximum_slot = std::max(maximum_slot, slot);
  if (impl_->parameters.size() < maximum_slot) {
    impl_->parameters.resize(maximum_slot);
  }
  if (name.has_value() && !impl_->parameters[slot - 1U].name.has_value()) {
    impl_->parameters[slot - 1U].name = std::move(*name);
  }
  parameter_bindings_[occurrence.expression.value] =
      BoundParameterId{static_cast<std::uint32_t>(slot - 1U)};
  return {};
}

bool StatementBinder::NeedsConstructionNormalization() const {
  return HasMultirowValues() || tree_.needs_construction_normalization() ||
         (tree_.has_function_calls() && options_.maximum_function_arguments < 8U);
}

BindExpected<void> StatementBinder::AssignParameters(std::span<ParameterOccurrence> precollected,
                                                     bool already_sorted) {
  if (NeedsConstructionNormalization()) {
    return NormalizeConstruction();
  }
  if (!has_parameters_) {
    return {};
  }
  compiler_detail::SmallVector<ParameterOccurrence, 8U> owned_occurrences;
  std::span<ParameterOccurrence> occurrences = precollected;
  if (occurrences.empty()) {
    bool sorted = true;
    std::size_t last_begin = 0U;
    for (std::size_t index = 0; index < tree_.expressions().size(); ++index) {
      const Expression& expression = tree_.expressions()[index];
      const auto* variable = std::get_if<VariableExpression>(&expression.payload);
      if (variable != nullptr) {
        const std::size_t begin = variable->token.begin().value();
        if (!owned_occurrences.empty() && begin < last_begin) {
          sorted = false;
        }
        last_begin = begin;
        owned_occurrences.push_back(ParameterOccurrence{
            .expression = ExpressionId{index},
            .span = variable->token,
        });
      }
    }
    occurrences =
        std::span<ParameterOccurrence>{owned_occurrences.data(), owned_occurrences.size()};
    already_sorted = sorted;
  }
  if (!already_sorted) {
    std::ranges::sort(occurrences, {}, [](const ParameterOccurrence& occurrence) {
      return occurrence.span.begin().value();
    });
  }

  ParameterAssignmentState assignment;
  for (const ParameterOccurrence& occurrence : occurrences) {
    if (auto assigned = AssignParameter(occurrence, assignment); !assigned.has_value()) {
      return assigned;
    }
  }
  return {};
}

bool StatementBinder::ConstructionHasSubquery(ExpressionId id) const noexcept {
  return !syntax_normalization_.empty() && syntax_normalization_[id.value].has_subquery;
}

bool StatementBinder::ConstructionHasFunction(ExpressionId id, bool children_have_function) const {
  if (!syntax_normalization_.empty()) {
    return syntax_normalization_[id.value].has_local_function;
  }
  return ExpressionHasLocalFunction(tree_.expression(id), [children_have_function](ExpressionId) {
    return children_have_function;
  });
}

ConstructionProperties StatementBinder::ActiveConstruction() const noexcept {
  return ConstructionProperties{
      .has_subquery_flag = active_syntax_query_flag_,
      .has_function_flag = active_syntax_function_flag_,
      .on_origin = active_on_origin_,
  };
}

ConstructionProperties StatementBinder::InputConstruction(
    BoundExpressionId left, BoundExpressionId right,
    std::optional<BoundOnOrigin> on_origin) const noexcept {
  const auto& left_properties = impl_->expressions[left.value()].properties;
  const auto& right_properties = impl_->expressions[right.value()].properties;
  return ConstructionProperties{
      .has_subquery_flag = left_properties.has_subquery_flag || right_properties.has_subquery_flag,
      .has_function_flag = left_properties.has_function_flag || right_properties.has_function_flag,
      .on_origin = on_origin,
  };
}

bool StatementBinder::IsParserTimeConstant(ExpressionId id, ParserConstantMode mode) {
  struct Frame {
    ExpressionId syntax;
    std::size_t next_child = 0;
    bool entered = false;
  };
  compiler_detail::ContinuationStack<Frame, 8U> pending;
  Frame current{.syntax = id};
  std::optional<bool> result;
  while (true) {
    if (result.has_value()) {
      if (pending.empty()) {
        return *result;
      }
      current = pending.Pop();
      if (!*result) {
        continue;
      }
      result.reset();
    }
    if (!current.entered) {
      current.entered = true;
      result = ParserConstantTerminal(current.syntax, mode);
      if (result.has_value()) {
        continue;
      }
    }
    if (const auto child = ParserConstantChild(current.syntax, current.next_child, mode);
        child.has_value()) {
      ++current.next_child;
      pending.Push(Frame{current});
      current = Frame{.syntax = *child};
      continue;
    }
    result = FinishParserConstant(current.syntax);
  }
}

std::optional<bool> StatementBinder::ParserConstantTerminal(ExpressionId id,
                                                            ParserConstantMode mode) {
  if (syntax_normalization_[id.value].constant != ParserConstant::None) {
    return true;
  }
  const Expression& expression = tree_.expression(id);
  return std::visit(
      [&](const auto& payload) -> std::optional<bool> {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, LiteralExpression>) {
          if (payload.kind == LiteralKind::True || payload.kind == LiteralKind::False) {
            syntax_normalization_[id.value].constant = payload.kind == LiteralKind::True
                                                           ? ParserConstant::TrueBoolean
                                                           : ParserConstant::FalseBoolean;
            return true;
          }
          if (payload.kind == LiteralKind::String && SpanText(payload.token).starts_with('"')) {
            return false;
          }
          return payload.kind != LiteralKind::CurrentDate &&
                 payload.kind != LiteralKind::CurrentTime &&
                 payload.kind != LiteralKind::CurrentTimestamp;
        } else if constexpr (std::is_same_v<Payload, VariableExpression>) {
          return true;
        } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
          if (payload.name.parts.size() == 1U) {
            const auto name = SpanText(payload.name.parts.front());
            if (NamesEqual(name, "true") || NamesEqual(name, "false")) {
              syntax_normalization_[id.value].constant = NamesEqual(name, "true")
                                                             ? ParserConstant::TrueBoolean
                                                             : ParserConstant::FalseBoolean;
              return true;
            }
          }
          return false;
        } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                             std::is_same_v<Payload, CollateExpression> ||
                             std::is_same_v<Payload, CastExpression> ||
                             std::is_same_v<Payload, NullTestExpression> ||
                             std::is_same_v<Payload, BetweenExpression> ||
                             std::is_same_v<Payload, CaseExpression> ||
                             std::is_same_v<Payload, ParenthesizedExpression>) {
          return std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
          if (mode == ParserConstantMode::NoIs &&
              (payload.op == BinaryOperator::Is || payload.op == BinaryOperator::IsNot)) {
            const auto* right = std::get_if<LiteralExpression>(
                &ParenthesesTransparentExpression(payload.right).payload);
            if (right != nullptr && right->kind == LiteralKind::Null) {
              return std::nullopt;
            }
            return false;
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<Payload, InExpression>) {
          return syntax_normalization_[id.value].membership == InSyntaxForm::EmptyDiscarded
                     ? std::optional{true}
                     : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
          if (payload.filter.has_value() || payload.over.has_value()) {
            // Native EP_WinFunc prunes before argument boolean normalization.
            return false;
          }
          return std::nullopt;
        } else {
          return false;
        }
      },
      expression.payload);
}

std::optional<ExpressionId> StatementBinder::ParserConstantChild(ExpressionId id, std::size_t index,
                                                                 ParserConstantMode mode) const {
  const auto& payload = tree_.expression(id).payload;
  if (const auto* function = std::get_if<FunctionCallExpression>(&payload); function != nullptr) {
    return index < function->arguments.size() ? std::optional{function->arguments[index]}
                                              : std::nullopt;
  }
  if (const auto* binary = std::get_if<BinaryExpression>(&payload);
      binary != nullptr && mode == ParserConstantMode::NoIs &&
      (binary->op == BinaryOperator::Is || binary->op == BinaryOperator::IsNot)) {
    return index == 0U ? std::optional{binary->left} : std::nullopt;
  }
  return SyntaxHeightChild(id, index);
}

bool StatementBinder::FinishParserConstant(ExpressionId id) {
  const auto* function = std::get_if<FunctionCallExpression>(&tree_.expression(id).payload);
  if (function == nullptr) {
    return true;
  }
  auto parts = NameParts(function->name);
  if (!parts.has_value() || parts->size() != 1U) {
    return false;
  }
  const auto name = parts->front();
  if (FunctionNameExists(name)) {
    const auto resolved = environment_.functions().Resolve(name, function->arguments.size());
    if (resolved.has_value()) {
      return (*resolved)->is_deterministic();
    }
  }
  return SpecialScalarAcceptsArgumentCount(SelectSpecialScalar(name), name,
                                           function->arguments.size());
}

std::optional<SourceSpan> StatementBinder::FirstConstructionCollation(
    std::span<const ExpressionId> children) const noexcept {
  for (const ExpressionId child : children) {
    const auto& collation = syntax_normalization_[child.value].explicit_collation;
    if (collation.has_value()) {
      return collation;
    }
  }
  return std::nullopt;
}

BindExpected<void> StatementBinder::NormalizeExpressionConstruction(ExpressionId id) {
  const std::size_t index = id.value;
  const auto& expression = tree_.expressions()[index];
  auto& normalized = syntax_normalization_[index];
  if (const auto* ident = std::get_if<IdentifierExpression>(&expression.payload);
      ident != nullptr) {
    const std::size_t height = ident->name.parts.size();
    if (auto admitted = ValidateResolutionHeight(height, expression.span); !admitted.has_value()) {
      return admitted;
    }
    normalized.construction_height = static_cast<std::uint16_t>(height);
    return {};
  }
  if (std::holds_alternative<VariableExpression>(expression.payload)) {
    if (auto admitted = ValidateResolutionHeight(1U, expression.span); !admitted.has_value()) {
      return admitted;
    }
    normalized.construction_height = 1U;
    return {};
  }
  if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      literal != nullptr) {
    if (auto validated = ValidateLiteralToken(
            *literal, std::holds_alternative<CreateTableStatement>(tree_.statement()));
        !validated.has_value()) {
      return validated;
    }
    normalized.has_local_function = literal->kind == LiteralKind::CurrentDate ||
                                    literal->kind == LiteralKind::CurrentTime ||
                                    literal->kind == LiteralKind::CurrentTimestamp;
    if (literal->kind == LiteralKind::Integer &&
        IntegerLiteralTruthHint(SpanText(literal->token)) == BoundTruthHint::AlwaysFalse) {
      normalized.constant = ParserConstant::FalseInteger;
    }
    if (auto admitted = ValidateResolutionHeight(1U, expression.span); !admitted.has_value()) {
      return admitted;
    }
    normalized.construction_height = 1U;
    return {};
  }
  if (has_subquery_expressions_) {
    normalized.has_subquery = std::visit(
        [this](const auto& payload) -> bool {
          using Payload = std::decay_t<decltype(payload)>;
          const auto child_has_subquery = [this](ExpressionId child) {
            return ConstructionHasSubquery(child);
          };
          if constexpr (std::is_same_v<Payload, SubqueryExpression>) {
            return true;
          } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                               std::is_same_v<Payload, CastExpression> ||
                               std::is_same_v<Payload, NullTestExpression>) {
            return child_has_subquery(payload.operand);
          } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
            return child_has_subquery(payload.operand) || child_has_subquery(payload.low) ||
                   child_has_subquery(payload.high);
          } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
            if (payload.base.has_value() && child_has_subquery(*payload.base)) {
              return true;
            }
            for (const CaseWhenClause& branch : payload.branches) {
              if (child_has_subquery(branch.when) || child_has_subquery(branch.then)) {
                return true;
              }
            }
            return payload.else_expression.has_value() &&
                   child_has_subquery(*payload.else_expression);
          } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
            return child_has_subquery(payload.inner);
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            return child_has_subquery(payload.left) || child_has_subquery(payload.right) ||
                   (payload.escape.has_value() && child_has_subquery(*payload.escape));
          } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
            if (std::ranges::any_of(payload.arguments, child_has_subquery)) {
              return true;
            }
            if (payload.over.has_value()) {
              if (std::ranges::any_of(payload.over->partition_by, child_has_subquery) ||
                  std::ranges::any_of(payload.over->order_by, [&](const OrderingTerm& term) {
                    return child_has_subquery(term.expression);
                  })) {
                return true;
              }
            }
            return false;
          } else if constexpr (std::is_same_v<Payload, InExpression>) {
            return child_has_subquery(payload.operand) ||
                   std::ranges::any_of(payload.values, child_has_subquery);
          } else if constexpr (std::is_same_v<Payload, RaiseExpression>) {
            return payload.message.has_value() && child_has_subquery(*payload.message);
          } else {
            return false;
          }
        },
        expression.payload);
  }
  normalized.has_local_function = ExpressionHasLocalFunction(
      expression,
      [this](ExpressionId child) { return syntax_normalization_[child.value].has_local_function; });
  if (const auto* function = std::get_if<FunctionCallExpression>(&expression.payload);
      function != nullptr && function->arguments.size() > options_.maximum_function_arguments &&
      !HasWildcardArgument(*function)) {
    auto parts = NameParts(function->name);
    if (!parts.has_value()) {
      return std::unexpected(parts.error());
    }
    return ValidateFunctionArgumentCount(function->arguments.size(), expression.span,
                                         parts->front());
  }
  if (const auto* membership = std::get_if<InExpression>(&expression.payload);
      membership != nullptr) {
    normalized.explicit_collation =
        syntax_normalization_[membership->operand.value].explicit_collation;
    if (!normalized.explicit_collation.has_value()) {
      normalized.explicit_collation = FirstConstructionCollation(membership->values);
    }
    if (membership->values.empty()) {
      normalized.membership = membership->has_local_function ? InSyntaxForm::EmptyPreserved
                                                             : InSyntaxForm::EmptyDiscarded;
      if (!membership->has_local_function) {
        normalized.constant =
            membership->negated ? ParserConstant::TrueBoolean : ParserConstant::FalseBoolean;
      }
    } else if (membership->values.size() == 1U &&
               IsParserTimeConstant(membership->values.front())) {
      normalized.membership = InSyntaxForm::SingletonEquality;
    }
  } else if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload);
             unary != nullptr) {
    normalized.unary_positive = unary->op == UnaryOperator::Positive;
    normalized.explicit_collation = syntax_normalization_[unary->operand.value].explicit_collation;
  } else if (const auto* binary = std::get_if<BinaryExpression>(&expression.payload);
             binary != nullptr) {
    normalized.explicit_collation =
        binary->escape.has_value()
            ? FirstConstructionCollation(std::array{binary->left, binary->right, *binary->escape})
            : FirstConstructionCollation(std::array{binary->left, binary->right});
    const auto known_false = [this](ExpressionId child) {
      const auto constant = syntax_normalization_[child.value].constant;
      return constant == ParserConstant::FalseBoolean || constant == ParserConstant::FalseInteger;
    };
    if (binary->op == BinaryOperator::And && !normalized.has_local_function &&
        (known_false(binary->left) || known_false(binary->right))) {
      normalized.constant = ParserConstant::FalseInteger;
    } else if ((binary->op == BinaryOperator::Is || binary->op == BinaryOperator::IsNot) &&
               IsParserFoldedNullTestOperand(binary->left)) {
      const auto* right =
          std::get_if<LiteralExpression>(&ParenthesesTransparentExpression(binary->right).payload);
      if (right != nullptr && right->kind == LiteralKind::Null) {
        normalized.constant = binary->op == BinaryOperator::Is ? ParserConstant::FalseInteger
                                                               : ParserConstant::TrueInteger;
      }
    }
  } else if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
             parenthesized != nullptr) {
    normalized.unary_positive = syntax_normalization_[parenthesized->inner.value].unary_positive;
    normalized.constant = syntax_normalization_[parenthesized->inner.value].constant;
    normalized.explicit_collation =
        syntax_normalization_[parenthesized->inner.value].explicit_collation;
  } else if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
             collate != nullptr) {
    normalized.explicit_collation = collate->collation;
  } else if (const auto* cast = std::get_if<CastExpression>(&expression.payload); cast != nullptr) {
    normalized.explicit_collation = syntax_normalization_[cast->operand.value].explicit_collation;
  } else if (const auto* null_test = std::get_if<NullTestExpression>(&expression.payload);
             null_test != nullptr) {
    normalized.explicit_collation =
        syntax_normalization_[null_test->operand.value].explicit_collation;
  } else if (const auto* between = std::get_if<BetweenExpression>(&expression.payload);
             between != nullptr) {
    normalized.explicit_collation =
        FirstConstructionCollation(std::array{between->operand, between->low, between->high});
  } else if (const auto* case_expr = std::get_if<CaseExpression>(&expression.payload);
             case_expr != nullptr) {
    if (case_expr->base.has_value()) {
      normalized.explicit_collation =
          syntax_normalization_[case_expr->base->value].explicit_collation;
    }
    for (const CaseWhenClause& branch : case_expr->branches) {
      if (normalized.explicit_collation.has_value()) {
        break;
      }
      normalized.explicit_collation =
          FirstConstructionCollation(std::array{branch.when, branch.then});
    }
    if (!normalized.explicit_collation.has_value() && case_expr->else_expression.has_value()) {
      normalized.explicit_collation =
          syntax_normalization_[case_expr->else_expression->value].explicit_collation;
    }
  } else if (const auto* function = std::get_if<FunctionCallExpression>(&expression.payload);
             function != nullptr) {
    normalized.explicit_collation = FirstConstructionCollation(function->arguments);
  }
  if (normalized.constant != ParserConstant::None) {
    normalized.explicit_collation.reset();
    normalized.has_subquery = false;
  }
  const std::size_t height =
      ComputeExpressionSyntaxHeight(ExpressionId{index}, [this](ExpressionId child) -> std::size_t {
        return syntax_normalization_[child.value].construction_height;
      });
  if (auto admitted = ValidateResolutionHeight(height, expression.span); !admitted.has_value()) {
    return admitted;
  }
  normalized.construction_height = static_cast<std::uint16_t>(height);
  return {};
}

bool StatementBinder::HasMultirowValues() const {
  bool found = false;
  VisitSyntaxQueryCores([&](const QueryCore& core) {
    const auto* values = std::get_if<ValuesCore>(&core);
    found = found || (values != nullptr && values->rows.size() > 1U);
  });
  return found;
}

BindExpected<void> StatementBinder::PrepareConstructionValuesRow(const ValuesCore& core,
                                                                 std::size_t row,
                                                                 BoundValuesProducerId producer,
                                                                 ExpressionPreparationPhase phase) {
  if (core.rows[row].size() > options_.maximum_result_columns) {
    return std::unexpected(BinderError(BindErrorCode::ResultColumnLimitExceeded, core.span,
                                       "too many columns in result set"));
  }
  struct RestorePreparationPhase {
    ExpressionPreparationPhase& phase;
    ExpressionPreparationPhase previous;
    ~RestorePreparationPhase() { phase = previous; }
  };
  const RestorePreparationPhase restore{
      .phase = preparation_phase_,
      .previous = std::exchange(preparation_phase_, phase),
  };
  if (phase == ExpressionPreparationPhase::Ordinary) {
    if (auto prepared = PrepareSources(SourceRowPreparation{.expressions = core.rows[row]});
        !prepared.has_value()) {
      return prepared;
    }
  }
  const BindScope scope{
      .source_columns = false,
      .result_aliases = false,
      .aggregates = AggregatePermission::Prohibited,
  };
  for (std::size_t column = 0; column < core.rows[row].size(); ++column) {
    const ExpressionId expression = core.rows[row][column];
    auto& cached = syntax_normalization_[expression.value].construction_binding;
    if (!cached.has_value()) {
      auto bound = BindExpression(expression, scope);
      if (!bound.has_value()) {
        return std::unexpected(bound.error());
      }
      auto& roots = impl_->native_values_generation_roots;
      if (roots.size() == roots.max_size()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                           tree_.expression(expression).span,
                                           "VALUES generation root count overflow"));
      }
      roots.push_back(BoundValuesGenerationRoot{
          .expression = *bound,
          .producer = producer,
          .column = column,
          .phase = phase == ExpressionPreparationPhase::IncomingValues
                       ? BoundValuesGenerationPhase::IncomingRow
                       : BoundValuesGenerationPhase::FirstRow,
      });
      cached = *bound;
    }
  }
  return {};
}

BindExpected<void> StatementBinder::ConstructValuesRow(NativeValuesConstruction& construction,
                                                       std::size_t row) {
  const ValuesCore& core = *construction.syntax;
  if (row == 0U) {
    construction.chunks.push_back(BoundValuesChunk{
        .row_begin = 0,
        .row_count = 1,
        .schedule = BoundValuesEvaluationSchedule::ConsumerFiltered,
    });
    return {};
  }
  const auto constant_row = [&](std::size_t index, ParserConstantMode mode) {
    return std::ranges::all_of(core.rows[index], [&](ExpressionId expression) {
      return IsParserTimeConstant(expression, mode);
    });
  };
  bool coroutine = constant_row(row, ParserConstantMode::NoIs);
  if (construction.in_cte_body &&
      core.rows[row].size() != core.rows[construction.current_row].size()) {
    coroutine = false;
  }
  auto producer = construction.producer;
  if (coroutine && !producer.has_value()) {
    // Admitted pre-resolution constant syntax has no CAST/column affinity.
    coroutine = constant_row(construction.current_row, ParserConstantMode::Normal);
    if (coroutine) {
      if (*next_values_producer_id_ == std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, core.span,
                                           "native VALUES producer ID overflow"));
      }
      producer = BoundValuesProducerId{(*next_values_producer_id_)++};
      if (auto prepared = PrepareConstructionValuesRow(core, construction.current_row, *producer);
          !prepared.has_value()) {
        return prepared;
      }
    }
  }
  if (!coroutine) {
    construction.producer.reset();
    construction.current_row = row;
    construction.chunks.push_back(BoundValuesChunk{
        .row_begin = row,
        .row_count = 1,
        .schedule = BoundValuesEvaluationSchedule::ConsumerFiltered,
    });
    return {};
  }
  if (core.rows[row].size() != core.rows[construction.current_row].size()) {
    return std::unexpected(BinderError(BindErrorCode::ValuesColumnCount, core.span,
                                       "all VALUES must have the same number of terms"));
  }
  if (!producer.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, core.span,
                                       "native VALUES producer identity is missing"));
  }
  if (auto prepared = PrepareConstructionValuesRow(core, row, *producer,
                                                   ExpressionPreparationPhase::IncomingValues);
      !prepared.has_value()) {
    return prepared;
  }
  BoundValuesChunk& chunk = construction.chunks.back();
  chunk.schedule = BoundValuesEvaluationSchedule::ProducerEager;
  ++chunk.row_count;
  construction.producer = producer;
  return {};
}

BindExpected<void> StatementBinder::NormalizeConstruction() {
  syntax_normalization_.resize(tree_.expressions().size());
  const bool has_multirow = HasMultirowValues();
  if (!has_multirow) {
    bool monotonic = true;
    std::size_t prev_end = 0U;
    for (const Expression& expr : tree_.expressions()) {
      const std::size_t end = expr.span.end().value();
      if (end < prev_end) {
        monotonic = false;
        break;
      }
      prev_end = end;
    }
    if (monotonic) {
      ParameterAssignmentState parameters;
      for (std::size_t index = 0; index < tree_.expressions().size(); ++index) {
        const ExpressionId expression{index};
        if (has_parameters_) {
          if (const auto* variable =
                  std::get_if<VariableExpression>(&tree_.expression(expression).payload);
              variable != nullptr) {
            if (auto assigned = AssignParameter(
                    ParameterOccurrence{.expression = expression, .span = variable->token},
                    parameters);
                !assigned.has_value()) {
              return assigned;
            }
          }
        }
        if (auto normalized = NormalizeExpressionConstruction(expression);
            !normalized.has_value()) {
          return normalized;
        }
      }
      return {};
    }
  }
  std::vector<NativeConstructionEvent> events;
  std::size_t event_count = tree_.expressions().size();
  bool overflow = event_count > events.max_size();
  std::vector<SourceSpan> cte_query_spans;
  if (has_multirow) {
    const auto collect_with = [&](const std::optional<WithClause>& with) {
      if (!with.has_value()) {
        return;
      }
      for (const CommonTableExpression& cte : with->expressions) {
        cte_query_spans.push_back(cte.query_span);
      }
    };
    if (const auto* select = std::get_if<SelectStatement>(&tree_.statement()); select != nullptr) {
      collect_with(select->with_clause);
    } else if (const auto* insert = std::get_if<InsertStatement>(&tree_.statement());
               insert != nullptr) {
      collect_with(insert->with_clause);
    } else if (const auto* update = std::get_if<UpdateStatement>(&tree_.statement());
               update != nullptr) {
      collect_with(update->with_clause);
    } else if (const auto* del = std::get_if<DeleteStatement>(&tree_.statement()); del != nullptr) {
      collect_with(del->with_clause);
    }
    for (const SelectStatement& query : tree_.select_queries()) {
      collect_with(query.with_clause);
    }
    const auto span_in_cte = [&](SourceSpan span) {
      return std::ranges::any_of(cte_query_spans, [&](SourceSpan outer) {
        return span.begin() >= outer.begin() && span.end() <= outer.end();
      });
    };
    VisitSyntaxQueryCores([&](const QueryCore& core) {
      const auto* values = std::get_if<ValuesCore>(&core);
      if (overflow || values == nullptr || values->rows.size() < 2U) {
        return;
      }
      auto& constructions = EnsureCold().values_constructions;
      if (values->rows.size() > events.max_size() - event_count ||
          constructions.size() == constructions.max_size()) {
        overflow = true;
        return;
      }
      event_count += values->rows.size();
      constructions.push_back(NativeValuesConstruction{
          .syntax = values,
          .in_cte_body = span_in_cte(values->span),
      });
    });
  }
  if (overflow) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "native construction event count overflow"));
  }
  events.reserve(event_count);
  for (std::size_t index = 0; index < tree_.expressions().size(); ++index) {
    events.push_back(NativeConstructionEvent{
        .source_end = tree_.expressions()[index].span.end().value(),
        .expression = ExpressionId{index},
    });
  }
  if (cold_.has_value() && !cold_->values_constructions.empty()) {
    auto& constructions = cold_->values_constructions;
    for (std::size_t index = 0; index < constructions.size(); ++index) {
      auto& construction = constructions[index];
      construction.chunks.reserve(construction.syntax->rows.size());
      for (std::size_t row = 0; row < construction.syntax->rows.size(); ++row) {
        std::size_t end = 0;
        for (const ExpressionId expression : construction.syntax->rows[row]) {
          end = std::max(end, tree_.expression(expression).span.end().value());
        }
        events.push_back(NativeConstructionEvent{
            .source_end = end,
            .values = index,
            .row = row,
        });
      }
    }
  }
  std::ranges::sort(
      events, [](const NativeConstructionEvent& left, const NativeConstructionEvent& right) {
        if (left.source_end != right.source_end) {
          return left.source_end < right.source_end;
        }
        if (left.expression.has_value() != right.expression.has_value()) {
          return left.expression.has_value();
        }
        if (left.expression.has_value()) {
          return left.expression->value < right.expression->value;
        }
        return left.values < right.values || (left.values == right.values && left.row < right.row);
      });
  ParameterAssignmentState parameters;
  for (const NativeConstructionEvent& event : events) {
    if (event.expression.has_value()) {
      const ExpressionId expression = *event.expression;
      if (const auto* variable =
              std::get_if<VariableExpression>(&tree_.expression(expression).payload);
          variable != nullptr) {
        if (auto assigned = AssignParameter(
                ParameterOccurrence{.expression = expression, .span = variable->token}, parameters);
            !assigned.has_value()) {
          return assigned;
        }
      }
      if (auto normalized = NormalizeExpressionConstruction(expression); !normalized.has_value()) {
        return normalized;
      }
    } else if (auto row =
                   ConstructValuesRow(EnsureCold().values_constructions[event.values], event.row);
               !row.has_value()) {
      return row;
    }
  }
  return {};
}

}  // namespace modern_sqlite::binder_detail
