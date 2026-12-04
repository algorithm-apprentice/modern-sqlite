#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

PlanLowerer::EmissionStepResult PlanLowerer::CompleteEmission(LoweringResult<void> emitted,
                                                              std::optional<RegisterId> value) {
  if (!emitted.has_value()) {
    return std::unexpected(std::move(emitted.error()));
  }
  return EmissionStep{EmissionComplete{.value = value}};
}

PlanLowerer::EmissionStepResult PlanLowerer::CompleteValueEmission(RegisterId output,
                                                                   LoweringResult<void> emitted) {
  return CompleteEmission(std::move(emitted), output);
}

PlanLowerer::EmissionStepResult PlanLowerer::DescendValue(
    BoundExpressionId id, RegisterId output, ValueDestination destination,
    std::optional<ConstantFactoring> factoring) {
  return EmissionStep{EmissionRequest{
      .expression = id,
      .output = output,
      .destination = destination,
      .factoring = factoring.value_or(statement_.constant_factoring),
  }};
}

PlanLowerer::EmissionStepResult PlanLowerer::DescendPreferred(BoundExpressionId id) {
  auto home = Home(id);
  if (!home.has_value()) {
    return std::unexpected(std::move(home.error()));
  }
  return DescendValue(id, *home, ValueDestination::Preferred);
}

PlanLowerer::EmissionStepResult PlanLowerer::DescendBranch(BoundExpressionId id, Label target,
                                                           ConditionalBranch branch,
                                                           bool jump_on_null) {
  return EmissionStep{EmissionRequest{.expression = id,
                                      .factoring = statement_.constant_factoring,
                                      .target = target,
                                      .branch = branch,
                                      .jump_on_null = jump_on_null}};
}

PlanLowerer::EmissionStepResult PlanLowerer::DescendMembership(BoundExpressionId id, Label matched,
                                                               Label missing, Label unknown) {
  return EmissionStep{EmissionRequest{
      .expression = id,
      .factoring = statement_.constant_factoring,
      .membership = MembershipTargets{.matched = matched, .missing = missing, .unknown = unknown}}};
}

LoweringResult<void> PlanLowerer::EmitExpressionLoop(BoundExpressionId id, RegisterId destination) {
  return EmitOperationLoop(EmissionRequest{
      .expression = id, .output = destination, .factoring = statement_.constant_factoring});
}

LoweringResult<void> PlanLowerer::EmitOperationLoop(EmissionRequest request) {
  compiler_detail::ContinuationStack<EmissionFrame> pending;
  EmissionFrame current{.request = request};
  std::optional<RegisterId> child_value;
  bool resume = false;
  while (true) {
    const RestoreConstantFactoring restore{
        .mode = statement_.constant_factoring,
        .previous = std::exchange(statement_.constant_factoring, current.request.factoring),
    };
    auto step = resume                                   ? ResumeEmission(current, child_value)
                : current.request.membership.has_value() ? BeginMembershipEmission(current)
                : current.request.target.has_value()     ? BeginBranchEmission(current)
                                                         : BeginValueEmission(current);
    resume = false;
    if (!step.has_value()) {
      return PropagateEmissionFailure(std::move(step.error()));
    }
    if (const auto* child = std::get_if<EmissionRequest>(&*step); child != nullptr) {
      const EmissionRequest next = *child;
      pending.Push(EmissionFrame{current});
      current = EmissionFrame{.request = next};
      continue;
    }
    const auto completed = std::get<EmissionComplete>(*step).value;
    const bool requires_value =
        !current.request.target.has_value() && !current.request.membership.has_value();
    const bool wrong_value =
        !completed.has_value() || (current.request.destination == ValueDestination::Fixed &&
                                   completed != current.request.output);
    if (requires_value ? wrong_value : completed.has_value()) {
      return std::unexpected(
          InternalFailure("expression completion does not match its requested destination"));
    }
    if (pending.empty()) {
      return {};
    }
    current = pending.Pop();
    child_value = completed;
    resume = true;
  }
}

LoweringResult<OnceExpressionSite> PlanLowerer::AllocateReachedOnceSite(
    BoundExpressionId expression) {
  auto result = ConvertProgramResult(AssumeValue(builder_).AllocateRegisters(1),
                                     "unable to allocate a reached-once expression result");
  if (!result.has_value()) {
    return std::unexpected(std::move(result.error()));
  }
  auto site = ConvertProgramResult(AssumeValue(builder_).AddOnceSite(),
                                   "unable to allocate an expression once site");
  if (!site.has_value()) {
    return std::unexpected(std::move(site.error()));
  }
  return OnceExpressionSite{.expression = expression, .result = *result, .site = *site};
}

PlanLowerer::EmissionStepResult PlanLowerer::BeginReachedOnceEmission(EmissionFrame& frame) {
  auto* traversal = statement_.once_generation;
  const bool replay = traversal != nullptr && traversal->replay;
  const bool callable = traversal != nullptr && traversal->form == OnceEmissionForm::Callable;
  auto binding = [&]() -> LoweringResult<OnceExpressionSite> {
    if (!replay) {
      auto site = AllocateReachedOnceSite(frame.request.expression);
      if (!site.has_value()) {
        return std::unexpected(std::move(site.error()));
      }
      if (callable) {
        auto entry = CreateLabel();
        if (!entry.has_value()) {
          return std::unexpected(std::move(entry.error()));
        }
        auto last = CreateLabel();
        if (!last.has_value()) {
          return std::unexpected(std::move(last.error()));
        }
        auto subroutine = ConvertProgramResult(
            AssumeValue(builder_).AddSubroutine(*entry, *last, SubroutineKind::kRead),
            "unable to register an original VALUES once definition");
        if (!subroutine.has_value()) {
          return std::unexpected(std::move(subroutine.error()));
        }
        site->callable =
            OnceCallable{.frame = this, .subroutine = *subroutine, .entry = *entry, .last = *last};
      }
      return *site;
    }
    if (traversal->next_site >= traversal->sites.size() ||
        traversal->sites[traversal->next_site].expression != frame.request.expression) {
      return std::unexpected(InternalFailure("once generation sequence differs"));
    }
    return traversal->sites[traversal->next_site++];
  }();
  if (!binding.has_value()) {
    return std::unexpected(std::move(binding.error()));
  }
  if (binding->callable.has_value() != callable) {
    return std::unexpected(InternalFailure("once generation form differs"));
  }
  std::optional<Label> end;
  if (!callable) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(std::move(label.error()));
    }
    end = *label;
  }
  if (!replay) {
    statement_.once_expression_results.push_back(binding->result);
    if (traversal != nullptr) {
      traversal->sites.push_back(*binding);
      ++traversal->next_site;
    }
  }
  if (callable) {
    const RegisterId result = frame.request.destination == ValueDestination::Preferred
                                  ? binding->result
                                  : frame.request.output;
    return CompleteValueEmission(
        result, EmitSubroutineValue(binding->callable->subroutine, binding->result, result));
  }
  auto gated = ConvertProgramResult(AssumeValue(builder_).EmitOnce(binding->site, *end),
                                    "unable to emit a reached-once expression gate");
  if (!gated.has_value()) {
    return std::unexpected(std::move(gated.error()));
  }
  frame.phase = EmissionPhase::ReachedOnceValue;
  frame.end = *end;
  return DescendValue(frame.request.expression, binding->result, ValueDestination::Fixed,
                      ConstantFactoring::Disabled);
}

LoweringResult<void> PlanLowerer::EmitNegativeNumericLiteral(const EmissionRequest& request,
                                                             BoundExpressionId operand) {
  auto& constant = literal_constants_[request.expression.value()];
  if (!constant.has_value()) {
    auto generated = [&]() -> LoweringResult<ConstantId> {
      const auto& expression = Expression(operand);
      if (const auto* token = std::get_if<BoundLiteralTokenExpression>(&expression.payload);
          token != nullptr) {
        return MaterializeLiteralConstant(*token, expression.span, true);
      }
      const auto& literal = std::get<BoundLiteralExpression>(expression.payload);
      if (literal.numeric_token_kind.has_value()) {
        const BoundSelect* owner = QueryOwner();
        if (owner == nullptr) {
          return std::unexpected(InternalFailure("numeric literal has no source owner"));
        }
        auto token = Slice(owner->source(), expression.span);
        if (!token.has_value()) {
          return std::unexpected(InternalFailure("numeric token is outside its source owner"));
        }
        return MaterializeLiteralConstant({.kind = *literal.numeric_token_kind, .token = *token},
                                          expression.span, true);
      }
      const auto integer = BoundExpressionIntegerLiteralValue(expressions_, operand);
      if (!integer.has_value()) {
        return std::unexpected(InternalFailure("numeric literal has no bounded integer value"));
      }
      return AddConstant(SqlValue::Integer(-static_cast<std::int64_t>(*integer)));
    }();
    if (!generated.has_value()) {
      return std::unexpected(std::move(generated.error()));
    }
    constant = *generated;
  }
  return Append(LoadConstantInstruction{.constant = *constant, .output = request.output});
}

PlanLowerer::EmissionStepResult PlanLowerer::BeginValueEmission(EmissionFrame& frame) {
  while (true) {
    const auto id = frame.request.expression;
    const auto output = frame.request.output;
    const ExpressionEmitter emit = SelectExpressionEmitter(id);
    if (emit != &PlanLowerer::EmitExpressionLoop) {
      return CompleteValueEmission(output, (this->*emit)(id, output));
    }
    if (statement_.constant_factoring == ConstantFactoring::Enabled &&
        IsReachedFunctionRoot(Expression(id))) {
      auto constant = IsConstantNotJoin(id);
      if (!constant.has_value()) {
        return CompleteEmission(NativeOriginFailure(constant.error()));
      }
      if (*constant) {
        return BeginReachedOnceEmission(frame);
      }
    }
    const auto& payload = Expression(id).payload;
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      frame.request.expression = alias->target;
      continue;
    }
    if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&payload);
        likelihood != nullptr) {
      frame.request.expression = likelihood->operand;
      continue;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&payload); collate != nullptr) {
      frame.request.expression = collate->operand;
      continue;
    }
    if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
      frame.phase = EmissionPhase::CastOperand;
      return DescendPreferred(cast->operand);
    }
    if (const auto* aff = std::get_if<BoundAffinityExpression>(&payload); aff != nullptr) {
      frame.phase = EmissionPhase::AffinityOperand;
      return DescendPreferred(aff->operand);
    }
    if (const auto* raise = std::get_if<BoundRaiseExpression>(&payload); raise != nullptr) {
      if (raise->message.has_value()) {
        frame.phase = EmissionPhase::RaiseMessage;
        return DescendPreferred(*raise->message);
      }
      return CompleteValueEmission(output, Append(RaiseInstruction{
                                               .action = BytecodeConflictAction::kIgnore,
                                               .output = output,
                                               .message = std::nullopt,
                                           }));
    }
    if (const auto* between = std::get_if<BoundBetweenExpression>(&payload); between != nullptr) {
      auto regs = ArgumentBlock(id);
      if (!regs.has_value()) {
        return std::unexpected(std::move(regs.error()));
      }
      frame.first_argument = *regs;
      frame.value_register = RegisterId{regs->value() + 1U};
      frame.null_register = RegisterId{regs->value() + 2U};
      frame.phase = EmissionPhase::BetweenOperand;
      return DescendValue(between->operand, frame.first_argument, ValueDestination::Fixed);
    }
    if (const auto* case_expr = std::get_if<BoundCaseExpression>(&payload); case_expr != nullptr) {
      auto regs = ArgumentBlock(id);
      if (!regs.has_value()) {
        return std::unexpected(std::move(regs.error()));
      }
      auto end = CreateLabel();
      if (!end.has_value()) {
        return std::unexpected(std::move(end.error()));
      }
      frame.first_argument = *regs;
      frame.value_register = RegisterId{regs->value() + 1U};
      frame.end = *end;
      frame.next_argument = 0U;
      frame.phase = EmissionPhase::CaseBase;
      return DescendValue(case_expr->base, frame.first_argument, ValueDestination::Fixed);
    }
    if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload); unary != nullptr) {
      if (unary->operation == BoundUnaryOperation::kNegative) {
        if (const auto operand = NumericLiteralOperand(unary->operand); operand.has_value()) {
          return CompleteValueEmission(output, EmitNegativeNumericLiteral(frame.request, *operand));
        }
        auto zero = EnsureZeroConstant();
        if (!zero.has_value()) {
          return std::unexpected(std::move(zero.error()));
        }
        auto zero_home = Home(id);
        if (!zero_home.has_value()) {
          return std::unexpected(std::move(zero_home.error()));
        }
        if (auto loaded = Append(LoadConstantInstruction{.constant = *zero, .output = *zero_home});
            !loaded.has_value()) {
          return std::unexpected(std::move(loaded.error()));
        }
        frame.first_argument = *zero_home;
        frame.phase = EmissionPhase::GeneralUnaryOperand;
        return DescendPreferred(unary->operand);
      }
      frame.phase = EmissionPhase::UnaryOperand;
      return DescendValue(unary->operand, output,
                          unary->operation == BoundUnaryOperation::kPositive
                              ? frame.request.destination
                              : ValueDestination::Preferred);
    }
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload); binary != nullptr) {
      auto selected = SimplifiedLogicalOperand(*binary);
      if (!selected.has_value()) {
        return CompleteEmission(NativeOriginFailure(selected.error()));
      }
      if (selected->has_value()) {
        frame.phase = EmissionPhase::LogicalCoercion;
        return DescendValue(**selected, output, ValueDestination::Preferred);
      }
      const bool query_logical =
          (binary->operation == BoundBinaryOperation::kLogicalAnd ||
           binary->operation == BoundBinaryOperation::kLogicalOr) &&
          (ExpressionHasSubqueryFlag(binary->left) || ExpressionHasSubqueryFlag(binary->right));
      if (query_logical) {
        auto skipped = CreateLabel();
        auto done = CreateLabel();
        if (!skipped.has_value()) {
          return std::unexpected(std::move(skipped.error()));
        }
        if (!done.has_value()) {
          return std::unexpected(std::move(done.error()));
        }
        frame.skipped = *skipped;
        frame.end = *done;
        frame.phase = EmissionPhase::QueryLogicalFirst;
        frame.right_first =
            ExpressionHasSubqueryFlag(binary->left) && !ExpressionHasSubqueryFlag(binary->right);
        const auto first = frame.right_first ? binary->right : binary->left;
        return DescendPreferred(first);
      }
      frame.phase = EmissionPhase::BinaryLeft;
      return DescendPreferred(binary->left);
    }
    if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload); call != nullptr) {
      return BeginScalarEmission(frame, *call);
    }
    if (const auto* coalesce = std::get_if<BoundCoalesceExpression>(&payload);
        coalesce != nullptr) {
      if (coalesce->arguments.empty()) {
        return CompleteEmission(
            std::unexpected(InternalFailure("coalesce expression has no arguments")));
      }
      if (coalesce->arguments.size() == 1U) {
        frame.request.expression = coalesce->arguments.front();
        continue;
      }
      auto end = CreateLabel();
      if (!end.has_value()) {
        return std::unexpected(std::move(end.error()));
      }
      frame.end = *end;
      frame.phase = EmissionPhase::CoalesceArgument;
      return DescendValue(coalesce->arguments.front(), output);
    }
    if (const auto* conditional = std::get_if<BoundConditionalExpression>(&payload);
        conditional != nullptr) {
      if (conditional->arguments.size() < 2U) {
        return CompleteEmission(RejectConditionalValue());
      }
      auto end = CreateLabel();
      if (!end.has_value()) {
        return std::unexpected(std::move(end.error()));
      }
      frame.end = *end;
      return NextConditionalEmission(frame, *conditional);
    }
    if (const auto* comparison = std::get_if<BoundComparisonExpression>(&payload);
        comparison != nullptr) {
      frame.phase = EmissionPhase::ComparisonLeft;
      return DescendPreferred(comparison->left);
    }
    if (const auto* truth = std::get_if<BoundTruthTestExpression>(&payload); truth != nullptr) {
      frame.phase = EmissionPhase::TruthOperand;
      return DescendPreferred(truth->operand);
    }
    if (const auto* membership = std::get_if<BoundInExpression>(&payload); membership != nullptr) {
      auto matched = CreateLabel();
      auto missing = CreateLabel();
      auto unknown = CreateLabel();
      auto done = CreateLabel();
      auto one = EnsureOneConstant();
      auto zero = EnsureZeroConstant();
      auto null = EnsureNullConstant();
      if (!matched.has_value()) {
        return std::unexpected(std::move(matched.error()));
      }
      if (!missing.has_value()) {
        return std::unexpected(std::move(missing.error()));
      }
      if (!unknown.has_value()) {
        return std::unexpected(std::move(unknown.error()));
      }
      if (!done.has_value()) {
        return std::unexpected(std::move(done.error()));
      }
      if (!one.has_value()) {
        return std::unexpected(std::move(one.error()));
      }
      if (!zero.has_value()) {
        return std::unexpected(std::move(zero.error()));
      }
      if (!null.has_value()) {
        return std::unexpected(std::move(null.error()));
      }
      frame.next = *matched;
      frame.skipped = *missing;
      frame.local = *unknown;
      frame.end = *done;
      frame.one = *one;
      frame.zero = *zero;
      frame.null = *null;
      frame.phase = EmissionPhase::MembershipValueResult;
      return DescendMembership(id, *matched, *missing, *unknown);
    }
    return CompleteEmission(
        std::unexpected(InternalFailure("value continuation has no typed operation")));
  }
}

PlanLowerer::EmissionStepResult PlanLowerer::BeginScalarEmission(
    EmissionFrame& frame, const BoundScalarCallExpression& call) {
  const auto id = frame.request.expression;
  const auto output = frame.request.output;
  auto argument_block = ArgumentBlock(id);
  if (!argument_block.has_value()) {
    return std::unexpected(std::move(argument_block.error()));
  }
  frame.first_argument = *argument_block;
  auto function = FunctionSymbol(call.function);
  auto collation = CollationSymbol(call.collation);
  if (!function.has_value()) {
    return std::unexpected(std::move(function.error()));
  }
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  frame.function = *function;
  frame.collation = *collation;
  if (call.function.value() >= functions_.size()) {
    return CompleteEmission(std::unexpected(InternalFailure("bound function ID is out of range")));
  }
  if (call.arguments.size() == 1U &&
      functions_[call.function.value()].column_argument_use != ColumnArgumentUse::FullValue &&
      !functions_[call.function.value()].uses_collation &&
      call.arguments.front().value() < expressions_.size()) {
    if (const auto* column =
            std::get_if<BoundColumnExpression>(&Expression(call.arguments.front()).payload);
        column != nullptr) {
      auto direct = FindDirectColumnSource(*column);
      if (!direct.has_value()) {
        return std::unexpected(std::move(direct.error()));
      }
      if (direct->has_value()) {
        return CompleteValueEmission(output, Append(CallColumnScalarInstruction{
                                                 .function = frame.function,
                                                 .cursor = (**direct).cursor,
                                                 .field = (**direct).field,
                                                 .argument = frame.first_argument,
                                                 .output = output,
                                                 .real_affinity = (**direct).real_affinity,
                                             }));
      }
    }
  }
  frame.phase = EmissionPhase::ScalarArgument;
  return NextScalarArgument(frame, call);
}

PlanLowerer::EmissionStepResult PlanLowerer::NextScalarArgument(
    EmissionFrame& frame, const BoundScalarCallExpression& call) {
  if (frame.next_argument == call.arguments.size()) {
    return CompleteValueEmission(
        frame.request.output,
        Append(CallScalarInstruction{
            .function = frame.function,
            .collation = frame.collation,
            .first_argument = frame.first_argument,
            .argument_count = static_cast<std::uint32_t>(call.arguments.size()),
            .output = frame.request.output,
        }));
  }
  return DescendValue(
      call.arguments[frame.next_argument],
      RegisterId{frame.first_argument.value() + static_cast<std::uint32_t>(frame.next_argument)});
}

PlanLowerer::EmissionStepResult PlanLowerer::NextCaseEmission(
    EmissionFrame& frame, const BoundCaseExpression& case_expr) {
  if (frame.next_argument < case_expr.branches.size()) {
    auto next = CreateLabel();
    if (!next.has_value()) {
      return std::unexpected(std::move(next.error()));
    }
    frame.next = *next;
    frame.phase = EmissionPhase::CaseWhen;
    return DescendPreferred(case_expr.branches[frame.next_argument].when);
  }
  if (case_expr.else_expression.has_value()) {
    frame.phase = EmissionPhase::CaseElse;
    return DescendValue(*case_expr.else_expression, frame.request.output);
  }
  return CompleteValueEmission(frame.request.output,
                               FinishConditionalNull(frame.request.output, AssumeValue(frame.end)));
}

PlanLowerer::EmissionStepResult PlanLowerer::NextConditionalEmission(
    EmissionFrame& frame, const BoundConditionalExpression& conditional) {
  const std::size_t pair_count = conditional.arguments.size() / 2U;
  if (frame.next_argument < pair_count) {
    auto next = CreateLabel();
    if (!next.has_value()) {
      return std::unexpected(std::move(next.error()));
    }
    frame.next = *next;
    frame.phase = EmissionPhase::ConditionalTest;
    return DescendBranch(conditional.arguments[frame.next_argument * 2U], *next,
                         ConditionalBranch::kFalse, true);
  }
  if (conditional.arguments.size() % 2U != 0U) {
    frame.phase = EmissionPhase::ConditionalDefault;
    return DescendValue(conditional.arguments.back(), frame.request.output);
  }
  return CompleteValueEmission(frame.request.output,
                               FinishConditionalNull(frame.request.output, AssumeValue(frame.end)));
}

PlanLowerer::EmissionStepResult PlanLowerer::BeginBranchEmission(EmissionFrame& frame) {
  while (true) {
    const auto id = frame.request.expression;
    if (id.value() >= expressions_.size()) {
      return CompleteEmission(
          std::unexpected(InternalFailure("conditional expression ID is out of range")));
    }
    const ExpressionEmitter emitter = SelectExpressionEmitter(id);
    if (emitter == &PlanLowerer::EmitRepresentativeExpression) {
      return EmitLeafBranch(frame, emitter);
    }
    const auto& payload = Expression(id).payload;
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload);
        binary != nullptr && (binary->operation == BoundBinaryOperation::kLogicalAnd ||
                              binary->operation == BoundBinaryOperation::kLogicalOr)) {
      auto selected = SimplifiedLogicalOperand(*binary);
      if (!selected.has_value()) {
        return CompleteEmission(NativeOriginFailure(selected.error()));
      }
      if (selected->has_value()) {
        frame.request.expression = **selected;
        continue;
      }
      auto first = binary->left;
      auto second = binary->right;
      if (ExpressionHasSubqueryFlag(first) && !ExpressionHasSubqueryFlag(second)) {
        std::swap(first, second);
      }
      frame.other = second;
      const bool is_and = binary->operation == BoundBinaryOperation::kLogicalAnd;
      if ((frame.request.branch == ConditionalBranch::kFalse && is_and) ||
          (frame.request.branch == ConditionalBranch::kTrue && !is_and)) {
        frame.phase = EmissionPhase::BranchSecond;
        return DescendBranch(first, AssumeValue(frame.request.target), frame.request.branch,
                             frame.request.jump_on_null);
      }
      auto other = CreateLabel();
      if (!other.has_value()) {
        return std::unexpected(std::move(other.error()));
      }
      frame.local = *other;
      frame.phase = EmissionPhase::BranchOpposite;
      return DescendBranch(first, *other,
                           frame.request.branch == ConditionalBranch::kTrue
                               ? ConditionalBranch::kFalse
                               : ConditionalBranch::kTrue,
                           !frame.request.jump_on_null);
    }
    if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
        unary != nullptr && unary->operation == BoundUnaryOperation::kLogicalNot) {
      frame.request.expression = unary->operand;
      frame.request.branch = frame.request.branch == ConditionalBranch::kTrue
                                 ? ConditionalBranch::kFalse
                                 : ConditionalBranch::kTrue;
      continue;
    }
    if (const auto* truth = std::get_if<BoundTruthTestExpression>(&payload); truth != nullptr) {
      const bool operand_matches =
          (frame.request.branch == ConditionalBranch::kTrue) != truth->negated;
      const bool operand_true = operand_matches ? truth->expected == BoundTruthValue::kTrue
                                                : truth->expected != BoundTruthValue::kTrue;
      frame.request.expression = truth->operand;
      frame.request.branch = operand_true ? ConditionalBranch::kTrue : ConditionalBranch::kFalse;
      frame.request.jump_on_null = !operand_matches;
      continue;
    }
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      frame.request.expression = alias->target;
      continue;
    }
    if (const auto* comparison = std::get_if<BoundComparisonExpression>(&payload);
        comparison != nullptr) {
      return BeginComparisonBranchEmission(frame, *comparison);
    }
    if (std::holds_alternative<BoundInExpression>(payload)) {
      auto after = CreateLabel();
      if (!after.has_value()) {
        return std::unexpected(std::move(after.error()));
      }
      frame.end = *after;
      frame.phase = EmissionPhase::MembershipBranchResult;
      return DescendMembership(
          id,
          frame.request.branch == ConditionalBranch::kTrue ? AssumeValue(frame.request.target)
                                                           : *after,
          frame.request.branch == ConditionalBranch::kFalse ? AssumeValue(frame.request.target)
                                                            : *after,
          frame.request.jump_on_null ? AssumeValue(frame.request.target) : *after);
    }
    if (emitter != &PlanLowerer::EmitExpressionLoop) {
      return EmitLeafBranch(frame, emitter);
    }
    frame.phase = EmissionPhase::BranchValue;
    auto home = Home(id);
    if (!home.has_value()) {
      return std::unexpected(std::move(home.error()));
    }
    frame.request.output = *home;
    return DescendValue(id, *home, ValueDestination::Preferred);
  }
}

PlanLowerer::EmissionStepResult PlanLowerer::BeginMembershipEmission(EmissionFrame& frame) {
  const auto id = frame.request.expression;
  const auto& membership = std::get<BoundInExpression>(Expression(id).payload);
  if (!membership.query.has_value() && membership.values.empty()) {
    return CompleteEmission(
        std::unexpected(InternalFailure("membership expression has no values or register block")));
  }
  auto block = ArgumentBlock(id);
  if (!block.has_value()) {
    return std::unexpected(std::move(block.error()));
  }
  auto& targets = AssumeValue(frame.request.membership);
  if (membership.negated) {
    std::swap(targets.matched, targets.missing);
  }
  frame.first_argument = *block;
  frame.value_register = RegisterId{block->value() + 1U};
  frame.null_register = RegisterId{block->value() + 2U};
  auto collation = CollationSymbol(membership.collation);
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  frame.collation = *collation;
  if (membership.query.has_value()) {
    const BoundQueryId query_id = *membership.query;
    const BoundSelect* owner = QueryOwner();
    if (owner == nullptr || query_id.value() == 0U ||
        query_id.value() > statement_.query_frames.size()) {
      return CompleteEmission(
          std::unexpected(InternalFailure("membership subquery has invalid query ownership")));
    }
    const bool correlated = !owner->query(query_id).captures.empty();
    auto created = ConvertProgramResult(
        AssumeValue(builder_).AddRelation(OrderingRecordDescriptor{
            .field_count = 1,
            .key_field_count = 1,
            .key_columns = {{.collation = frame.collation}},
            .relation_purpose = correlated ? RelationPurpose::ScopedMembership
                                           : RelationPurpose::ReusableMembership,
            .track_nulls = targets.missing != targets.unknown,
        }),
        "unable to add subquery membership relation");
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
    }
    frame.relation = *created;
    frame.close_membership_relation = correlated;
    if (correlated) {
      if (auto opened = Append(OpenRelationInstruction{.relation = *created});
          !opened.has_value()) {
        return std::unexpected(std::move(opened.error()));
      }
      if (auto populated = statement_.query_frames[query_id.value() - 1U]->EmitMembershipQuery(
              *this, *created, membership.affinity);
          !populated.has_value()) {
        return std::unexpected(std::move(populated.error()));
      }
      if (auto sealed = Append(SealRelationInstruction{.relation = *created});
          !sealed.has_value()) {
        return std::unexpected(std::move(sealed.error()));
      }
    } else {
      auto ready = CreateLabel();
      if (!ready.has_value()) {
        return std::unexpected(std::move(ready.error()));
      }
      auto checked =
          ConvertProgramResult(AssumeValue(builder_).EmitCheckRelationMembership(*created, *ready),
                               "unable to emit lazy subquery membership readiness");
      if (!checked.has_value()) {
        return std::unexpected(std::move(checked.error()));
      }
      if (auto populated = statement_.query_frames[query_id.value() - 1U]->EmitMembershipQuery(
              *this, *created, membership.affinity);
          !populated.has_value()) {
        return std::unexpected(std::move(populated.error()));
      }
      if (auto sealed = Append(SealRelationInstruction{.relation = *created});
          !sealed.has_value()) {
        return std::unexpected(std::move(sealed.error()));
      }
      if (auto bound = BindLabel(*ready); !bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
    }
    frame.phase = EmissionPhase::MembershipOperand;
    return DescendValue(membership.operand, frame.first_argument, ValueDestination::Fixed,
                        ConstantFactoring::Disabled);
  }
  const bool reusable =
      membership.rhs_is_constant && membership.values.size() > kMaximumLinearMembershipTerms;
  if (reusable) {
    auto created = ConvertProgramResult(AssumeValue(builder_).AddRelation(OrderingRecordDescriptor{
                                            .field_count = 1,
                                            .key_field_count = 1,
                                            .key_columns = {{.collation = frame.collation}},
                                            .relation_purpose = RelationPurpose::ReusableMembership,
                                            .track_nulls = targets.missing != targets.unknown,
                                        }),
                                        "unable to add reusable membership relation");
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
    }
    frame.relation = *created;
    auto ready = CreateLabel();
    if (!ready.has_value()) {
      return std::unexpected(std::move(ready.error()));
    }
    frame.end = *ready;
    auto checked =
        ConvertProgramResult(AssumeValue(builder_).EmitCheckRelationMembership(*created, *ready),
                             "unable to emit lazy membership readiness");
    if (!checked.has_value()) {
      return std::unexpected(std::move(checked.error()));
    }
    frame.phase = EmissionPhase::MembershipBuildValue;
    return NextMembershipBuild(frame, membership);
  }
  auto comparison = Home(id);
  if (!comparison.has_value()) {
    return std::unexpected(std::move(comparison.error()));
  }
  frame.request.output = *comparison;
  frame.phase = EmissionPhase::MembershipOperand;
  return DescendValue(membership.operand, frame.first_argument, ValueDestination::Fixed,
                      ConstantFactoring::Disabled);
}

PlanLowerer::EmissionStepResult PlanLowerer::NextMembershipBuild(
    EmissionFrame& frame, const BoundInExpression& membership) {
  if (frame.next_argument < membership.values.size()) {
    return DescendValue(membership.values[frame.next_argument], frame.value_register);
  }
  if (auto sealed = Append(SealRelationInstruction{.relation = AssumeValue(frame.relation)});
      !sealed.has_value()) {
    return std::unexpected(std::move(sealed.error()));
  }
  if (auto bound = BindLabel(AssumeValue(frame.end)); !bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  frame.phase = EmissionPhase::MembershipOperand;
  return DescendValue(membership.operand, frame.first_argument, ValueDestination::Fixed,
                      ConstantFactoring::Disabled);
}

PlanLowerer::EmissionStepResult PlanLowerer::NextLinearMembership(
    EmissionFrame& frame, const BoundInExpression& membership) {
  if (frame.next_argument < membership.values.size()) {
    return DescendValue(membership.values[frame.next_argument], frame.value_register,
                        ValueDestination::Preferred);
  }
  const auto& targets = AssumeValue(frame.request.membership);
  if (targets.missing != targets.unknown) {
    if (auto absent = EmitJumpIf(frame.null_register, JumpCondition::kIfNull, targets.unknown);
        !absent.has_value()) {
      return std::unexpected(std::move(absent.error()));
    }
  }
  return CompleteEmission(EmitJump(targets.missing));
}

PlanLowerer::EmissionStepResult PlanLowerer::EmitLeafBranch(EmissionFrame& frame,
                                                            ExpressionEmitter emitter) {
  auto value = Home(frame.request.expression);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  if (auto emitted = (this->*emitter)(frame.request.expression, *value); !emitted.has_value()) {
    return std::unexpected(std::move(emitted.error()));
  }
  return CompleteEmission(EmitRegisterBranch(*value, AssumeValue(frame.request.target),
                                             frame.request.branch, frame.request.jump_on_null));
}

PlanLowerer::EmissionStepResult PlanLowerer::BeginComparisonBranchEmission(
    EmissionFrame& frame, const BoundComparisonExpression& comparison) {
  const auto id = frame.request.expression;
  auto output = Home(id);
  if (!output.has_value()) {
    return std::unexpected(std::move(output.error()));
  }
  frame.request.output = *output;
  const bool null_equal =
      comparison.comparison == SqlComparison::kIs || comparison.comparison == SqlComparison::kIsNot;
  const bool left_query = ExpressionHasSubqueryFlag(comparison.left);
  const bool right_query = ExpressionHasSubqueryFlag(comparison.right);
  if (null_equal || !ExpressionHasSubqueryFlag(id) || (!left_query && !right_query)) {
    frame.phase = EmissionPhase::ComparisonLeft;
    return DescendPreferred(comparison.left);
  }
  const bool right_first = left_query && !right_query && ExpressionMayBeNull(comparison.right);
  frame.right_first = right_first;
  const auto first = right_first ? comparison.right : comparison.left;
  frame.other = right_first ? comparison.left : comparison.right;
  auto first_home = Home(first);
  if (!first_home.has_value()) {
    return std::unexpected(std::move(first_home.error()));
  }
  frame.first_argument = *first_home;
  frame.first_null_edge = right_first || (right_query && ExpressionMayBeNull(comparison.left));
  frame.phase = EmissionPhase::BranchComparisonFirst;
  return DescendValue(first, frame.first_argument, ValueDestination::Preferred);
}

PlanLowerer::EmissionStepResult PlanLowerer::ResumeEmission(EmissionFrame& frame,
                                                            std::optional<RegisterId> child_value) {
  const auto id = frame.request.expression;
  const auto output = frame.request.output;
  const auto& payload = Expression(id).payload;
  switch (frame.phase) {
    case EmissionPhase::ReachedOnceValue: {
      if (auto bound = BindLabel(AssumeValue(frame.end)); !bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      if (frame.request.destination == ValueDestination::Preferred) {
        return CompleteValueEmission(AssumeValue(child_value));
      }
      return CompleteValueEmission(
          output, Append(CopyInstruction{.input = AssumeValue(child_value), .output = output}));
    }
    case EmissionPhase::UnaryOperand: {
      const auto& unary = std::get<BoundUnaryExpression>(payload);
      return unary.operation == BoundUnaryOperation::kPositive
                 ? CompleteValueEmission(AssumeValue(child_value))
                 : CompleteValueEmission(output, Append(UnaryInstruction{
                                                     .operation = ToUnaryOperation(unary.operation),
                                                     .input = AssumeValue(child_value),
                                                     .output = output}));
    }
    case EmissionPhase::GeneralUnaryOperand: {
      return CompleteValueEmission(
          output, EmitBinaryResult(BinaryOperation::kSubtract,
                                   {frame.first_argument, AssumeValue(child_value)}, output));
    }
    case EmissionPhase::CastOperand: {
      const auto& cast = std::get<BoundCastExpression>(payload);
      return CompleteValueEmission(output, Append(CastInstruction{
                                               .input = AssumeValue(child_value),
                                               .target = cast.target,
                                               .output = output,
                                           }));
    }
    case EmissionPhase::AffinityOperand: {
      const auto& aff = std::get<BoundAffinityExpression>(payload);
      const RegisterId src = AssumeValue(child_value);
      if (aff.affinity == TypeAffinity::kReal) {
        if (const auto applied =
                Append(RealStorageAffinityInstruction{.input = src, .output = output});
            !applied.has_value()) {
          return CompleteValueEmission(output, applied);
        }
      } else if (aff.affinity != TypeAffinity::kNone && aff.affinity != TypeAffinity::kBlob) {
        if (const auto applied = Append(
                ApplyAffinityInstruction{.input = src, .affinity = aff.affinity, .output = output});
            !applied.has_value()) {
          return CompleteValueEmission(output, applied);
        }
      } else if (src != output) {
        if (const auto copied = Append(CopyInstruction{.input = src, .output = output});
            !copied.has_value()) {
          return CompleteValueEmission(output, copied);
        }
      }
      if (aff.check_strict) {
        const CatalogSnapshot* catalog =
            bound_select_ != nullptr
                ? bound_select_->catalog()
                : (bound_update_ != nullptr
                       ? bound_update_->catalog()
                       : (bound_delete_ != nullptr
                              ? bound_delete_->catalog()
                              : (bound_insert_ != nullptr ? bound_insert_->catalog() : nullptr)));
        if (catalog != nullptr && aff.catalog_table.value < catalog->tables().size()) {
          const CatalogTable& tbl = catalog->table(aff.catalog_table);
          if (aff.catalog_column.value < tbl.columns.size()) {
            const CatalogColumn& col = tbl.columns[aff.catalog_column.value];
            if (col.declared_type.has_value()) {
              const std::string_view type_name = *col.declared_type;
              StrictColumnType strict_type = StrictColumnType::kAny;
              if (CatalogNamesEqual(type_name, "INT") || CatalogNamesEqual(type_name, "INTEGER")) {
                strict_type = StrictColumnType::kInt;
              } else if (CatalogNamesEqual(type_name, "REAL")) {
                strict_type = StrictColumnType::kReal;
              } else if (CatalogNamesEqual(type_name, "TEXT")) {
                strict_type = StrictColumnType::kText;
              } else if (CatalogNamesEqual(type_name, "BLOB")) {
                strict_type = StrictColumnType::kBlob;
              }
              if (strict_type != StrictColumnType::kAny) {
                auto msg_const =
                    AddConstant(SqlValue::Text("cannot store value in " + std::string{type_name} +
                                               " column " + tbl.name + "." + col.name));
                if (!msg_const.has_value()) {
                  return std::unexpected(msg_const.error());
                }
                if (const auto checked = Append(StrictTypeCheckInstruction{
                        .value = output,
                        .message = *msg_const,
                        .type = strict_type,
                    });
                    !checked.has_value()) {
                  return CompleteValueEmission(output, checked);
                }
                if (bound_select_ == nullptr) {
                  if (const auto marked =
                          ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                               "unable to mark STRICT virtual check may-abort");
                      !marked.has_value()) {
                    return CompleteValueEmission(output, marked);
                  }
                }
              }
            }
          }
        }
      }
      return CompleteValueEmission(output, {});
    }
    case EmissionPhase::RaiseMessage: {
      const auto& raise = std::get<BoundRaiseExpression>(payload);
      BytecodeConflictAction action = BytecodeConflictAction::kAbort;
      if (raise.action == RaiseAction::kRollback) {
        action = BytecodeConflictAction::kRollback;
      } else if (raise.action == RaiseAction::kFail) {
        action = BytecodeConflictAction::kFail;
      } else if (raise.action == RaiseAction::kIgnore) {
        action = BytecodeConflictAction::kIgnore;
      }
      return CompleteValueEmission(output, Append(RaiseInstruction{
                                               .action = action,
                                               .output = output,
                                               .message = AssumeValue(child_value),
                                           }));
    }
    case EmissionPhase::BetweenOperand: {
      const auto& between = std::get<BoundBetweenExpression>(payload);
      frame.phase = EmissionPhase::BetweenLow;
      return DescendPreferred(between.low);
    }
    case EmissionPhase::BetweenLow: {
      const auto& between = std::get<BoundBetweenExpression>(payload);
      auto low_collation = CollationSymbol(between.low_collation);
      if (!low_collation.has_value()) {
        return std::unexpected(std::move(low_collation.error()));
      }
      if (auto emitted = Append(CompareInstruction{
              .comparison = SqlComparison::kGreaterEqual,
              .affinity = between.low_affinity,
              .collation = *low_collation,
              .left = frame.first_argument,
              .right = AssumeValue(child_value),
              .output = frame.value_register,
          });
          !emitted.has_value()) {
        return std::unexpected(std::move(emitted.error()));
      }
      frame.phase = EmissionPhase::BetweenHigh;
      return DescendPreferred(between.high);
    }
    case EmissionPhase::BetweenHigh: {
      const auto& between = std::get<BoundBetweenExpression>(payload);
      auto high_collation = CollationSymbol(between.high_collation);
      if (!high_collation.has_value()) {
        return std::unexpected(std::move(high_collation.error()));
      }
      if (auto emitted = Append(CompareInstruction{
              .comparison = SqlComparison::kLessEqual,
              .affinity = between.high_affinity,
              .collation = *high_collation,
              .left = frame.first_argument,
              .right = AssumeValue(child_value),
              .output = frame.null_register,
          });
          !emitted.has_value()) {
        return std::unexpected(std::move(emitted.error()));
      }
      if (auto combined = EmitBinaryResult(BinaryOperation::kLogicalAnd,
                                           {frame.value_register, frame.null_register}, output);
          !combined.has_value()) {
        return std::unexpected(std::move(combined.error()));
      }
      if (between.negated) {
        if (auto inverted = Append(UnaryInstruction{
                .operation = UnaryOperation::kLogicalNot,
                .input = output,
                .output = output,
            });
            !inverted.has_value()) {
          return std::unexpected(std::move(inverted.error()));
        }
      }
      return CompleteValueEmission(output);
    }
    case EmissionPhase::CaseBase: {
      return NextCaseEmission(frame, std::get<BoundCaseExpression>(payload));
    }
    case EmissionPhase::CaseWhen: {
      const auto& case_expr = std::get<BoundCaseExpression>(payload);
      const auto& branch = case_expr.branches[frame.next_argument];
      auto collation = CollationSymbol(branch.collation);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      if (auto compared = Append(CompareInstruction{
              .comparison = SqlComparison::kEqual,
              .affinity = branch.affinity,
              .collation = *collation,
              .left = frame.first_argument,
              .right = AssumeValue(child_value),
              .output = frame.value_register,
          });
          !compared.has_value()) {
        return std::unexpected(std::move(compared.error()));
      }
      if (auto branched = EmitRegisterBranch(frame.value_register, AssumeValue(frame.next),
                                             ConditionalBranch::kFalse, true);
          !branched.has_value()) {
        return std::unexpected(std::move(branched.error()));
      }
      frame.phase = EmissionPhase::CaseThen;
      return DescendValue(branch.then, output);
    }
    case EmissionPhase::CaseThen: {
      if (auto finished = FinishConditionalArm(AssumeValue(frame.end), AssumeValue(frame.next));
          !finished.has_value()) {
        return std::unexpected(std::move(finished.error()));
      }
      ++frame.next_argument;
      return NextCaseEmission(frame, std::get<BoundCaseExpression>(payload));
    }
    case EmissionPhase::CaseElse: {
      return CompleteValueEmission(AssumeValue(child_value), BindLabel(AssumeValue(frame.end)));
    }
    case EmissionPhase::BinaryLeft: {
      const auto& binary = std::get<BoundBinaryExpression>(payload);
      frame.first_argument = AssumeValue(child_value);
      frame.phase = EmissionPhase::BinaryRight;
      return DescendPreferred(binary.right);
    }
    case EmissionPhase::BinaryRight: {
      const auto& binary = std::get<BoundBinaryExpression>(payload);
      return CompleteValueEmission(
          output, EmitBinaryResult(ToBinaryOperation(binary.operation),
                                   {frame.first_argument, AssumeValue(child_value)}, output));
    }
    case EmissionPhase::LogicalCoercion:
      return CompleteValueEmission(output, EmitLogicalCoercion(AssumeValue(child_value), output));
    case EmissionPhase::QueryLogicalFirst: {
      const auto& binary = std::get<BoundBinaryExpression>(payload);
      const auto second = frame.right_first ? binary.left : binary.right;
      frame.first_argument = AssumeValue(child_value);
      const auto condition = binary.operation == BoundBinaryOperation::kLogicalOr
                                 ? JumpCondition::kIfTrue
                                 : JumpCondition::kIfFalse;
      if (auto jumped = EmitJumpIf(frame.first_argument, condition, AssumeValue(frame.skipped));
          !jumped.has_value()) {
        return std::unexpected(std::move(jumped.error()));
      }
      frame.phase = EmissionPhase::QueryLogicalSecond;
      return DescendPreferred(second);
    }
    case EmissionPhase::QueryLogicalSecond:
      return FinishQueryLogicalEmission(frame, AssumeValue(child_value));
    case EmissionPhase::ScalarArgument:
      ++frame.next_argument;
      return NextScalarArgument(frame, std::get<BoundScalarCallExpression>(payload));
    case EmissionPhase::CoalesceArgument: {
      const auto& coalesce = std::get<BoundCoalesceExpression>(payload);
      ++frame.next_argument;
      if (frame.next_argument == coalesce.arguments.size()) {
        return CompleteValueEmission(AssumeValue(child_value), BindLabel(AssumeValue(frame.end)));
      }
      if (auto jumped = EmitJumpIf(AssumeValue(child_value), JumpCondition::kIfNotNull,
                                   AssumeValue(frame.end));
          !jumped.has_value()) {
        return std::unexpected(std::move(jumped.error()));
      }
      return DescendValue(coalesce.arguments[frame.next_argument], output);
    }
    case EmissionPhase::ConditionalTest: {
      const auto& conditional = std::get<BoundConditionalExpression>(payload);
      frame.phase = EmissionPhase::ConditionalValue;
      return DescendValue(conditional.arguments[frame.next_argument * 2U + 1U], output);
    }
    case EmissionPhase::ConditionalValue:
      if (auto finished = FinishConditionalArm(AssumeValue(frame.end), AssumeValue(frame.next));
          !finished.has_value()) {
        return std::unexpected(std::move(finished.error()));
      }
      ++frame.next_argument;
      return NextConditionalEmission(frame, std::get<BoundConditionalExpression>(payload));
    case EmissionPhase::ConditionalDefault:
      return CompleteValueEmission(AssumeValue(child_value), BindLabel(AssumeValue(frame.end)));
    case EmissionPhase::BranchValue:
      return CompleteEmission(EmitRegisterBranch(AssumeValue(child_value),
                                                 AssumeValue(frame.request.target),
                                                 frame.request.branch, frame.request.jump_on_null));
    case EmissionPhase::BranchSecond:
      frame.phase = EmissionPhase::BranchComplete;
      return DescendBranch(frame.other, AssumeValue(frame.request.target), frame.request.branch,
                           frame.request.jump_on_null);
    case EmissionPhase::BranchOpposite:
      frame.phase = EmissionPhase::BranchBindLocal;
      return DescendBranch(frame.other, AssumeValue(frame.request.target), frame.request.branch,
                           frame.request.jump_on_null);
    case EmissionPhase::BranchBindLocal:
      return CompleteEmission(BindLabel(AssumeValue(frame.local)));
    case EmissionPhase::BranchComplete:
      return CompleteEmission();
    case EmissionPhase::ComparisonLeft: {
      const auto& comparison = std::get<BoundComparisonExpression>(payload);
      frame.first_argument = AssumeValue(child_value);
      frame.phase = EmissionPhase::ComparisonRight;
      return DescendPreferred(comparison.right);
    }
    case EmissionPhase::ComparisonRight:
      if (auto compared =
              EmitComparisonResult(std::get<BoundComparisonExpression>(payload),
                                   {frame.first_argument, AssumeValue(child_value)}, output);
          !compared.has_value()) {
        return std::unexpected(std::move(compared.error()));
      }
      return frame.request.target.has_value()
                 ? CompleteEmission(EmitRegisterBranch(output, AssumeValue(frame.request.target),
                                                       frame.request.branch,
                                                       frame.request.jump_on_null))
                 : CompleteValueEmission(output);
    case EmissionPhase::TruthOperand:
      return CompleteValueEmission(
          output, FinishTruthTest(AssumeValue(child_value),
                                  std::get<BoundTruthTestExpression>(payload), output));
    case EmissionPhase::BranchComparisonFirst:
      frame.first_argument = AssumeValue(child_value);
      if (frame.first_null_edge) {
        if (frame.request.jump_on_null) {
          if (auto skipped = EmitJumpIf(frame.first_argument, JumpCondition::kIfNull,
                                        AssumeValue(frame.request.target));
              !skipped.has_value()) {
            return std::unexpected(std::move(skipped.error()));
          }
        } else {
          auto fallthrough = CreateLabel();
          if (!fallthrough.has_value()) {
            return std::unexpected(std::move(fallthrough.error()));
          }
          frame.local = *fallthrough;
          if (auto skipped = EmitJumpIf(frame.first_argument, JumpCondition::kIfNull, *fallthrough);
              !skipped.has_value()) {
            return std::unexpected(std::move(skipped.error()));
          }
        }
      }
      frame.phase = EmissionPhase::BranchComparisonSecond;
      return DescendPreferred(frame.other);
    case EmissionPhase::BranchComparisonSecond: {
      const std::array operands = frame.right_first
                                      ? std::array{AssumeValue(child_value), frame.first_argument}
                                      : std::array{frame.first_argument, AssumeValue(child_value)};
      if (auto compared =
              EmitComparisonResult(std::get<BoundComparisonExpression>(payload), operands, output);
          !compared.has_value()) {
        return std::unexpected(std::move(compared.error()));
      }
      if (auto jumped = EmitRegisterBranch(output, AssumeValue(frame.request.target),
                                           frame.request.branch, frame.request.jump_on_null);
          !jumped.has_value()) {
        return std::unexpected(std::move(jumped.error()));
      }
      return frame.local.has_value() ? CompleteEmission(BindLabel(AssumeValue(frame.local)))
                                     : CompleteEmission();
    }
    case EmissionPhase::MembershipBuildValue: {
      const auto& membership = std::get<BoundInExpression>(payload);
      const RegisterId value = AssumeValue(child_value);
      const auto affinity =
          membership.affinity == TypeAffinity::kReal ? TypeAffinity::kNumeric : membership.affinity;
      if (affinity != TypeAffinity::kNone && affinity != TypeAffinity::kBlob) {
        if (auto applied = Append(
                ApplyAffinityInstruction{.input = value, .affinity = affinity, .output = value});
            !applied.has_value()) {
          return std::unexpected(std::move(applied.error()));
        }
      }
      auto inserted = CreateLabel();
      if (!inserted.has_value()) {
        return std::unexpected(std::move(inserted.error()));
      }
      auto insertion = ConvertProgramResult(
          AssumeValue(builder_).EmitInsertRelation(AssumeValue(frame.relation), value, 1,
                                                   RelationInsertMode::kKeepExisting, *inserted),
          "unable to emit membership key insertion");
      if (!insertion.has_value()) {
        return std::unexpected(std::move(insertion.error()));
      }
      if (auto bound = BindLabel(*inserted); !bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      ++frame.next_argument;
      return NextMembershipBuild(frame, membership);
    }
    case EmissionPhase::MembershipOperand: {
      frame.first_argument = AssumeValue(child_value);
      const auto& membership = std::get<BoundInExpression>(payload);
      const auto& targets = AssumeValue(frame.request.membership);
      if (frame.relation.has_value()) {
        if (membership.query.has_value()) {
          if (membership.affinity != TypeAffinity::kNone &&
              membership.affinity != TypeAffinity::kBlob) {
            if (auto applied = Append(ApplyAffinityInstruction{
                    .input = frame.first_argument,
                    .affinity = membership.affinity,
                    .output = frame.first_argument,
                });
                !applied.has_value()) {
              return std::unexpected(std::move(applied.error()));
            }
          }
        }
        if (frame.close_membership_relation) {
          auto local_matched = CreateLabel();
          auto local_missing = CreateLabel();
          if (!local_matched.has_value()) {
            return std::unexpected(std::move(local_matched.error()));
          }
          if (!local_missing.has_value()) {
            return std::unexpected(std::move(local_missing.error()));
          }
          Label local_unknown = *local_missing;
          if (targets.missing != targets.unknown) {
            auto created_unknown = CreateLabel();
            if (!created_unknown.has_value()) {
              return std::unexpected(std::move(created_unknown.error()));
            }
            local_unknown = *created_unknown;
          }
          auto probe = ConvertProgramResult(AssumeValue(builder_).EmitProbeRelationMembership(
                                                AssumeValue(frame.relation), frame.first_argument,
                                                *local_matched, *local_missing, local_unknown),
                                            "unable to emit correlated membership probe");
          if (!probe.has_value()) {
            return std::unexpected(std::move(probe.error()));
          }
          const auto emit_close_jump = [&](Label local, Label target) -> LoweringResult<void> {
            if (auto bound = BindLabel(local); !bound.has_value()) {
              return bound;
            }
            if (auto closed =
                    Append(CloseRelationInstruction{.relation = AssumeValue(frame.relation)});
                !closed.has_value()) {
              return closed;
            }
            return EmitJump(target);
          };
          if (auto done = emit_close_jump(*local_matched, targets.matched); !done.has_value()) {
            return std::unexpected(std::move(done.error()));
          }
          if (auto done = emit_close_jump(*local_missing, targets.missing); !done.has_value()) {
            return std::unexpected(std::move(done.error()));
          }
          if (targets.missing != targets.unknown) {
            if (auto done = emit_close_jump(local_unknown, targets.unknown); !done.has_value()) {
              return std::unexpected(std::move(done.error()));
            }
          }
          return CompleteEmission();
        }
        auto probe = ConvertProgramResult(AssumeValue(builder_).EmitProbeRelationMembership(
                                              AssumeValue(frame.relation), frame.first_argument,
                                              targets.matched, targets.missing, targets.unknown),
                                          "unable to emit borrowed membership probe");
        if (!probe.has_value()) {
          return std::unexpected(std::move(probe.error()));
        }
        return CompleteEmission();
      }
      if (targets.missing != targets.unknown) {
        if (auto initialized = Append(BinaryInstruction{.operation = BinaryOperation::kBitwiseAnd,
                                                        .left = frame.first_argument,
                                                        .right = frame.first_argument,
                                                        .output = frame.null_register});
            !initialized.has_value()) {
          return std::unexpected(std::move(initialized.error()));
        }
      }
      frame.phase = EmissionPhase::MembershipLinearValue;
      return NextLinearMembership(frame, std::get<BoundInExpression>(payload));
    }
    case EmissionPhase::MembershipLinearValue: {
      const auto& membership = std::get<BoundInExpression>(payload);
      const auto& targets = AssumeValue(frame.request.membership);
      const RegisterId value = AssumeValue(child_value);
      if (targets.missing != targets.unknown) {
        if (auto accumulated = Append(BinaryInstruction{.operation = BinaryOperation::kBitwiseAnd,
                                                        .left = frame.null_register,
                                                        .right = value,
                                                        .output = frame.null_register});
            !accumulated.has_value()) {
          return std::unexpected(std::move(accumulated.error()));
        }
      }
      if (auto compared = Append(CompareInstruction{.comparison = SqlComparison::kEqual,
                                                    .affinity = membership.affinity,
                                                    .collation = frame.collation,
                                                    .left = frame.first_argument,
                                                    .right = value,
                                                    .output = output});
          !compared.has_value()) {
        return std::unexpected(std::move(compared.error()));
      }
      if (auto found = EmitJumpIf(output, JumpCondition::kIfTrue, targets.matched);
          !found.has_value()) {
        return std::unexpected(std::move(found.error()));
      }
      ++frame.next_argument;
      return NextLinearMembership(frame, membership);
    }
    case EmissionPhase::MembershipValueResult:
      return FinishMembershipValue(frame);
    case EmissionPhase::MembershipBranchResult:
      return CompleteEmission(BindLabel(AssumeValue(frame.end)));
    case EmissionPhase::Enter:
      return CompleteEmission(
          std::unexpected(InternalFailure("emission continuation has no parent operation")));
  }
  return CompleteEmission(
      std::unexpected(InternalFailure("emission continuation phase is invalid")));
}

PlanLowerer::EmissionStepResult PlanLowerer::FinishMembershipValue(EmissionFrame& frame) {
  const std::array results{std::pair{AssumeValue(frame.next), frame.one},
                           std::pair{AssumeValue(frame.skipped), frame.zero},
                           std::pair{AssumeValue(frame.local), frame.null}};
  for (const auto& [target, constant] : results) {
    if (auto bound = BindLabel(target); !bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    if (auto loaded =
            Append(LoadConstantInstruction{.constant = constant, .output = frame.request.output});
        !loaded.has_value()) {
      return std::unexpected(std::move(loaded.error()));
    }
    if (auto completed = EmitJump(AssumeValue(frame.end)); !completed.has_value()) {
      return std::unexpected(std::move(completed.error()));
    }
  }
  return CompleteValueEmission(frame.request.output, BindLabel(AssumeValue(frame.end)));
}

PlanLowerer::EmissionStepResult PlanLowerer::FinishQueryLogicalEmission(EmissionFrame& frame,
                                                                        RegisterId second) {
  const auto& binary =
      std::get<BoundBinaryExpression>(Expression(frame.request.expression).payload);
  const std::array operands = frame.right_first ? std::array{second, frame.first_argument}
                                                : std::array{frame.first_argument, second};
  if (auto combined =
          EmitBinaryResult(ToBinaryOperation(binary.operation), operands, frame.request.output);
      !combined.has_value()) {
    return std::unexpected(std::move(combined.error()));
  }
  if (auto jumped = EmitJump(AssumeValue(frame.end)); !jumped.has_value()) {
    return std::unexpected(std::move(jumped.error()));
  }
  if (auto bound = BindLabel(AssumeValue(frame.skipped)); !bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto coerced = EmitLogicalCoercion(frame.first_argument, frame.request.output);
      !coerced.has_value()) {
    return std::unexpected(std::move(coerced.error()));
  }
  return CompleteValueEmission(frame.request.output, BindLabel(AssumeValue(frame.end)));
}

LoweringResult<void> PlanLowerer::EmitExpression(BoundExpressionId id, RegisterId destination) {
  const ExpressionEmitter emit = SelectExpressionEmitter(id);
  return (this->*emit)(id, destination);
}

LoweringResult<RegisterId> PlanLowerer::EmitExpressionAtHome(BoundExpressionId id) {
  auto home = Home(id);
  if (!home.has_value()) {
    return std::unexpected(std::move(home.error()));
  }
  if (auto emitted = EmitExpression(id, *home); !emitted.has_value()) {
    return std::unexpected(std::move(emitted.error()));
  }
  return *home;
}

PlanLowerer::ExpressionEmitter PlanLowerer::SelectExpressionEmitter(BoundExpressionId id) const {
  if (id.value() >= expressions_.size()) {
    return &PlanLowerer::EmitInvalidExpression;
  }
  if (grouped_aggregate_query_ &&
      read_registers_->aggregate_expression_source ==
          lowering_internal::AggregateExpressionSource::Representative &&
      id.value() < grouped_key_expression_registers_.size() &&
      grouped_key_expression_registers_[id.value()].has_value()) {
    return &PlanLowerer::EmitRepresentativeExpression;
  }
  const BoundExpression& expression = Expression(id);
  if (expression.payload.valueless_by_exception()) {
    return &PlanLowerer::EmitUnsupportedExpression;
  }
  if (const auto* binary = std::get_if<BoundBinaryExpression>(&expression.payload);
      binary != nullptr &&
      (binary->operation == BoundBinaryOperation::kLogicalAnd ||
       binary->operation == BoundBinaryOperation::kLogicalOr) &&
      (ExpressionHasSubqueryFlag(binary->left) || ExpressionHasSubqueryFlag(binary->right))) {
    return &PlanLowerer::EmitExpressionLoop;
  }
  return std::visit(
      [](const auto& payload) -> ExpressionEmitter {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, BoundLiteralExpression> ||
                      std::is_same_v<Payload, BoundLiteralTokenExpression> ||
                      std::is_same_v<Payload, BoundParameterExpression> ||
                      std::is_same_v<Payload, BoundCurrentTimeExpression> ||
                      std::is_same_v<Payload, BoundColumnExpression> ||
                      std::is_same_v<Payload, BoundRowIdExpression> ||
                      std::is_same_v<Payload, BoundAggregateCallExpression> ||
                      std::is_same_v<Payload, BoundSubqueryExpression>) {
          return &PlanLowerer::EmitExpressionPayload<Payload>;
        } else {
          return &PlanLowerer::EmitExpressionLoop;
        }
      },
      expression.payload);
}

LoweringResult<void> PlanLowerer::EmitInvalidExpression(BoundExpressionId, RegisterId) {
  return std::unexpected(InternalFailure("bound expression ID is out of range"));
}

LoweringResult<void> PlanLowerer::EmitUnsupportedExpression(BoundExpressionId, RegisterId) {
  return std::unexpected(InternalFailure("bound expression kind is unsupported"));
}

LoweringResult<void> PlanLowerer::EmitRepresentativeExpression(BoundExpressionId id,
                                                               RegisterId destination) {
  return Append(CopyInstruction{
      .input = AssumeValue(grouped_key_expression_registers_[id.value()]),
      .output = destination,
  });
}

}  // namespace modern_sqlite::lowering_detail
