#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

bool StatementBinder::ResolutionHeightAllowed(std::size_t height) const noexcept {
  return height <= kMaximumExpressionConstructionDepth - resolution_height_;
}

BindFailure StatementBinder::ResolutionHeightError(SourceSpan span) const {
  return BinderError(BindErrorCode::ExpressionDepthExceeded, span,
                     "Expression tree is too large (maximum depth " +
                         std::to_string(kMaximumExpressionConstructionDepth) + ")");
}

BindExpected<void> StatementBinder::ValidateResolutionHeight(std::size_t height,
                                                             SourceSpan span) const {
  if (!ResolutionHeightAllowed(height)) {
    return std::unexpected(ResolutionHeightError(span));
  }
  return {};
}

BindExpected<BoundExpressionId> StatementBinder::RejectExpression(BindErrorCode code,
                                                                  const SourceSpan& span,
                                                                  std::string_view message) const {
  return std::unexpected(BinderError(code, span, message));
}

BindExpected<BoundExpressionId> StatementBinder::RejectResolutionHeight(
    const SourceSpan& span) const {
  return std::unexpected(ResolutionHeightError(span));
}

StatementBinder::BindingStepResult StatementBinder::CompleteBinding(
    BindExpected<BoundExpressionId> bound) {
  if (!bound.has_value()) {
    return std::unexpected(bound.error());
  }
  return BindingStep{std::in_place_type<BoundExpressionId>, *bound};
}

StatementBinder::BindingStepResult StatementBinder::DescendBinding(ExpressionId syntax,
                                                                   BindScope scope) {
  return BindingStep{std::in_place_type<BindingChild>, syntax, scope};
}

bool StatementBinder::CanProduceBindingValue(const BindingFrame& frame) const noexcept {
  if (frame.scope.purpose == BindingPurpose::Executable) {
    return true;
  }
  if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
    assert(ordinary_names_ != nullptr);
    return !frame.nonvalue_child && !ordinary_names_->error.has_value();
  }
  assert(comparison_names_ != nullptr);
  return !frame.nonvalue_child && !comparison_names_->failed &&
         !comparison_names_->encountered_query;
}

StatementBinder::BindingStep StatementBinder::CompleteNameBindingWithoutValue() const {
  if (ordinary_names_ != nullptr) {
    assert(ordinary_names_->error.has_value());
    return SuppressedNameFailure{};
  }
  assert(comparison_names_ != nullptr);
  return comparison_names_->failed ? BindingStep{SuppressedNameFailure{}}
                                   : BindingStep{UnmaterializedQuery{}};
}

BindExpected<BoundExpressionId> StatementBinder::RequireBindingValue(
    BindExpected<BindingCompletion> completion, SourceSpan span) const {
  if (!completion.has_value()) {
    return std::unexpected(completion.error());
  }
  if (const auto* expression = std::get_if<BoundExpressionId>(&*completion);
      expression != nullptr) {
    return *expression;
  }
  return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                     "comparison-only completion escaped executable binding"));
}

template <BindingPurpose purpose>
BindExpected<StatementBinder::BindingOutput<purpose>> StatementBinder::BindExpression(
    ExpressionId id, BindScope scope, std::size_t root_height) {
  assert(scope.purpose == purpose);
  if (ordinary_names_ == nullptr && !syntax_normalization_.empty()) {
    const auto& cached = syntax_normalization_[id.value].construction_binding;
    if (cached.has_value()) {
      const BoundExpressionId bound = *cached;
      if (bound.value() >= impl_->expressions.size()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                           tree_.expression(id).span,
                                           "VALUES construction binding is no longer retained"));
      }
      if constexpr (purpose == BindingPurpose::Executable) {
        return bound;
      } else {
        return BindingCompletion{bound};
      }
    }
  }
  if constexpr (purpose == BindingPurpose::Executable) {
    if (ordinary_names_ == nullptr &&
        (syntax_normalization_.empty() ||
         syntax_normalization_[id.value].constant == ParserConstant::None)) {
      const Expression& expression = tree_.expression(id);
      const auto& payload = expression.payload;
      if (std::holds_alternative<LiteralExpression>(payload) ||
          std::holds_alternative<IdentifierExpression>(payload) ||
          std::holds_alternative<VariableExpression>(payload)) {
        return BindExecutableLeaf(id, scope, root_height);
      }
      if (const auto* bin = std::get_if<BinaryExpression>(&payload);
          bin != nullptr && !bin->escape.has_value() && bin->op != BinaryOperator::Regexp &&
          bin->op != BinaryOperator::NotRegexp) {
        const auto is_simple_leaf = [&](ExpressionId child_id) noexcept -> bool {
          if (!syntax_normalization_.empty()) {
            const auto& norm = syntax_normalization_[child_id.value];
            if (norm.construction_binding.has_value() || norm.constant != ParserConstant::None) {
              return false;
            }
          }
          const auto& cp = tree_.expression(child_id).payload;
          return std::holds_alternative<LiteralExpression>(cp) ||
                 std::holds_alternative<IdentifierExpression>(cp) ||
                 std::holds_alternative<VariableExpression>(cp);
        };
        if (is_simple_leaf(bin->left) && is_simple_leaf(bin->right)) [[likely]] {
          return BindExecutableBinaryLeaves(id, *bin, expression.span, scope, root_height);
        }
      }
    }
  }
  const std::size_t height = BindingRootHeight(id, root_height);
  if (!ResolutionHeightAllowed(height)) {
    return std::unexpected(ResolutionHeightError(tree_.expression(id).span));
  }
  const bool function_flag = ConstructionHasFunction(id);
  struct RestoreBindingState {
    StatementBinder& binder;
    std::optional<BoundQueryId> previous_owner;
    bool previous_value;
    bool previous_subquery;
    bool previous_function;
    std::optional<BoundOnOrigin> previous_on_origin;
    std::size_t height;
    ~RestoreBindingState() {
      binder.resolution_height_ -= height;
      binder.expression_owner_ = previous_owner;
      binder.active_value_required_ = previous_value;
      binder.active_syntax_query_flag_ = previous_subquery;
      binder.active_syntax_function_flag_ = previous_function;
      binder.active_on_origin_ = previous_on_origin;
    }
  };
  const RestoreBindingState restore{
      .binder = *this,
      .previous_owner = std::exchange(expression_owner_, active_query_),
      .previous_value =
          std::exchange(active_value_required_, scope.purpose == BindingPurpose::Executable &&
                                                    scope.requires_value && !binding_only_),
      .previous_subquery = std::exchange(active_syntax_query_flag_, ConstructionHasSubquery(id)),
      .previous_function = std::exchange(active_syntax_function_flag_, function_flag),
      .previous_on_origin = std::exchange(active_on_origin_, scope.on_origin),
      .height = height,
  };
  resolution_height_ += height;
  if constexpr (purpose == BindingPurpose::ComparisonNames) {
    assert(comparison_names_ != nullptr);
    return BindExpressionLoop<BindingPurpose::ComparisonNames>(id, scope);
  } else {
    const BindingRootMethod bind = SelectBindingRoot(id);
    auto bound = (this->*bind)(id, scope);
    if (!bound.has_value()) {
      return std::unexpected(bound.error());
    }
    return RecordExpressionOrigin(*bound, id);
  }
}

struct StatementBinder::ScopedLeafBindingState {
  StatementBinder& binder;
  std::optional<BoundQueryId> previous_owner;
  bool previous_value;
  bool previous_subquery;
  bool previous_function;
  std::optional<BoundOnOrigin> previous_on_origin;
  std::size_t height;

  ScopedLeafBindingState(StatementBinder& target, BindScope scope, bool syntax_function_flag,
                         std::size_t added_height) noexcept
      : binder(target),
        previous_owner(std::exchange(target.expression_owner_, target.active_query_)),
        previous_value(std::exchange(target.active_value_required_,
                                     scope.requires_value && !target.binding_only_)),
        previous_subquery(std::exchange(target.active_syntax_query_flag_, false)),
        previous_function(std::exchange(target.active_syntax_function_flag_, syntax_function_flag)),
        previous_on_origin(std::exchange(target.active_on_origin_, scope.on_origin)),
        height(added_height) {
    target.resolution_height_ += added_height;
  }

  ScopedLeafBindingState(const ScopedLeafBindingState&) = delete;
  ScopedLeafBindingState& operator=(const ScopedLeafBindingState&) = delete;

  ~ScopedLeafBindingState() {
    binder.resolution_height_ -= height;
    binder.expression_owner_ = previous_owner;
    binder.active_value_required_ = previous_value;
    binder.active_syntax_query_flag_ = previous_subquery;
    binder.active_syntax_function_flag_ = previous_function;
    binder.active_on_origin_ = previous_on_origin;
  }
};

BindExpected<BoundExpressionId> StatementBinder::BindExecutableLeaf(ExpressionId id,
                                                                    BindScope scope,
                                                                    std::size_t root_height) {
  const Expression& expression = tree_.expression(id);
  const auto& payload = expression.payload;
  const auto* literal = std::get_if<LiteralExpression>(&payload);
  const auto* identifier =
      literal == nullptr ? std::get_if<IdentifierExpression>(&payload) : nullptr;
  const auto* variable = (literal == nullptr && identifier == nullptr)
                             ? std::get_if<VariableExpression>(&payload)
                             : nullptr;
  const std::size_t height =
      (binding_validated_template_ || expression_owner_ == active_query_)
          ? 0U
          : (root_height != 0U ? root_height
                               : (identifier != nullptr ? identifier->name.parts.size() : 1U));
  if (!ResolutionHeightAllowed(height)) {
    return std::unexpected(ResolutionHeightError(expression.span));
  }
  const bool is_current_time =
      literal != nullptr &&
      (literal->kind == LiteralKind::CurrentDate || literal->kind == LiteralKind::CurrentTime ||
       literal->kind == LiteralKind::CurrentTimestamp);
  const ScopedLeafBindingState restore{*this, scope, is_current_time, height};
  assert(literal != nullptr || identifier != nullptr || variable != nullptr);
  auto bound = literal != nullptr
                   ? BindLiteral(*literal, expression.span, scope)
                   : (identifier != nullptr ? BindIdentifier(*identifier, scope)
                                            : BindVariable(id, *variable, expression.span));
  if (!bound.has_value()) {
    return std::unexpected(bound.error());
  }
  if (bound->value() < impl_->expression_origins.size() && id.value < tree_.expressions().size()) {
    auto& origin = impl_->expression_origins[bound->value()];
    if (!origin.has_value()) {
      origin = id;
    }
    return *bound;
  }
  return RecordExpressionOrigin(*bound, id);
}

BindExpected<BoundExpressionId> StatementBinder::BindExecutableBinaryLeaves(
    ExpressionId id, const BinaryExpression& bin, SourceSpan span, BindScope scope,
    std::size_t root_height) {
  const Expression& left_expr = tree_.expression(bin.left);
  const Expression& right_expr = tree_.expression(bin.right);
  const auto leaf_height = [](const Expression& e) noexcept -> std::size_t {
    if (const auto* ident = std::get_if<IdentifierExpression>(&e.payload); ident != nullptr) {
      return ident->name.parts.size();
    }
    return 1U;
  };
  const auto leaf_is_current_time = [](const Expression& e) noexcept -> bool {
    const auto* lit = std::get_if<LiteralExpression>(&e.payload);
    return lit != nullptr &&
           (lit->kind == LiteralKind::CurrentDate || lit->kind == LiteralKind::CurrentTime ||
            lit->kind == LiteralKind::CurrentTimestamp);
  };
  const std::size_t expr_height =
      std::min(std::max(leaf_height(left_expr), leaf_height(right_expr)) + 1U,
               kMaximumExpressionConstructionDepth + 1U);
  const std::size_t height = (binding_validated_template_ || expression_owner_ == active_query_)
                                 ? 0U
                                 : (root_height != 0U ? root_height : expr_height);
  if (!ResolutionHeightAllowed(height)) {
    return std::unexpected(ResolutionHeightError(span));
  }
  const bool left_fn = leaf_is_current_time(left_expr);
  const bool right_fn = leaf_is_current_time(right_expr);
  const bool fn_flag = IsPatternOperation(bin.op) || left_fn || right_fn;
  const ScopedLeafBindingState restore{*this, scope, left_fn, height};
  const auto bind_leaf_child = [&](ExpressionId cid,
                                   const Expression& cexpr) -> BindExpected<BoundExpressionId> {
    BindExpected<BoundExpressionId> res = [&]() {
      if (const auto* ident = std::get_if<IdentifierExpression>(&cexpr.payload); ident != nullptr) {
        return BindIdentifier(*ident, scope);
      }
      if (const auto* lit = std::get_if<LiteralExpression>(&cexpr.payload); lit != nullptr) {
        return BindLiteral(*lit, cexpr.span, scope);
      }
      return BindVariable(cid, std::get<VariableExpression>(cexpr.payload), cexpr.span);
    }();
    if (!res.has_value()) {
      return res;
    }
    if (res->value() < impl_->expression_origins.size() && cid.value < tree_.expressions().size()) {
      auto& origin = impl_->expression_origins[res->value()];
      if (!origin.has_value()) {
        origin = cid;
      }
      return *res;
    }
    return RecordExpressionOrigin(*res, cid);
  };
  auto bound_left = bind_leaf_child(bin.left, left_expr);
  if (!bound_left.has_value()) {
    return std::unexpected(bound_left.error());
  }
  active_syntax_function_flag_ = right_fn;
  auto bound_right = bind_leaf_child(bin.right, right_expr);
  if (!bound_right.has_value()) {
    return std::unexpected(bound_right.error());
  }
  active_syntax_function_flag_ = fn_flag;
  auto bound_bin = FinishBinaryBinding(bin, span, *bound_left, *bound_right);
  if (!bound_bin.has_value()) {
    return std::unexpected(bound_bin.error());
  }
  if (bound_bin->value() < impl_->expression_origins.size() &&
      id.value < tree_.expressions().size()) {
    auto& origin = impl_->expression_origins[bound_bin->value()];
    if (!origin.has_value()) {
      origin = id;
    }
    return *bound_bin;
  }
  return RecordExpressionOrigin(*bound_bin, id);
}

BindExpected<BoundExpressionId> StatementBinder::RecordExpressionOrigin(BoundExpressionId bound,
                                                                        ExpressionId syntax) {
  if (bound.value() >= impl_->expression_origins.size() ||
      syntax.value >= tree_.expressions().size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "bound expression origin is out of range"));
  }
  auto& origin = impl_->expression_origins[bound.value()];
  if (!origin.has_value()) {
    origin = syntax;
  }
  return bound;
}

StatementBinder::BindingRootMethod StatementBinder::SelectBindingRoot(ExpressionId id) const {
  if (ordinary_names_ != nullptr) {
    return &StatementBinder::BindOrdinaryNameExpression;
  }
  if (!syntax_normalization_.empty() &&
      syntax_normalization_[id.value].constant != ParserConstant::None) {
    return &StatementBinder::BindNormalizedExpression;
  }
  const auto& payload = tree_.expression(id).payload;
  if (payload.valueless_by_exception()) {
    return &StatementBinder::BindUnsupportedExpression;
  }
  return std::visit(
      [](const auto& value) -> BindingRootMethod {
        using Payload = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Payload, LiteralExpression> ||
                      std::is_same_v<Payload, VariableExpression> ||
                      std::is_same_v<Payload, IdentifierExpression> ||
                      std::is_same_v<Payload, SubqueryExpression>) {
          return &StatementBinder::BindLeafPayload<Payload>;
        } else if constexpr (std::is_same_v<Payload, WildcardExpression>) {
          return &StatementBinder::BindUnsupportedExpression;
        } else {
          return &StatementBinder::BindExpressionLoop<>;
        }
      },
      payload);
}

std::size_t StatementBinder::BindingRootHeight(ExpressionId id,
                                               std::size_t requested_height) const {
  return binding_validated_template_ || expression_owner_ == active_query_
             ? 0U
             : (requested_height == 0U ? ExpressionSyntaxHeight(id) : requested_height);
}

BindExpected<BoundExpressionId> StatementBinder::BindOrdinaryNameExpression(ExpressionId id,
                                                                            BindScope scope) {
  assert(ordinary_names_ != nullptr && binding_only_);
  scope.purpose = BindingPurpose::OrdinaryNames;
  auto bound = BindExpressionLoop<BindingPurpose::OrdinaryNames>(id, scope);
  if (!bound.has_value()) {
    return std::unexpected(bound.error());
  }
  if (ordinary_names_->error.has_value()) {
    return std::unexpected(RecordFailure(*ordinary_names_->error));
  }
  return RequireBindingValue(bound, tree_.expression(id).span);
}

void StatementBinder::ActivateBindingExpression(ExpressionId id, const BindScope& scope,
                                                bool children_have_function) {
  const bool function_flag = ConstructionHasFunction(id, children_have_function);
  expression_owner_ = active_query_;
  active_value_required_ =
      scope.purpose == BindingPurpose::Executable && scope.requires_value && !binding_only_;
  active_syntax_query_flag_ = ConstructionHasSubquery(id);
  active_syntax_function_flag_ = function_flag;
  active_on_origin_ = scope.on_origin;
}

bool StatementBinder::RecoverFunctionNameAbort(BindingFrame& frame) const {
  const auto& call = std::get<FunctionCallExpression>(tree_.expression(frame.syntax).payload);
  frame.nonvalue_child = true;
  switch (frame.phase) {
    case BindingPhase::ScalarArguments:
    case BindingPhase::LazyArguments:
    case BindingPhase::InvalidArguments:
    case BindingPhase::LikelihoodArguments:
    case BindingPhase::AggregateArguments:
      assert(!call.arguments.empty());
      frame.next_argument = call.arguments.size() - 1U;
      return true;
    case BindingPhase::AggregateOrdering:
      assert(!call.order_by.empty());
      frame.next_argument = call.order_by.size() - 1U;
      return true;
    case BindingPhase::AggregateFilter:
      return true;
    default:
      return false;
  }
}

BindExpected<StatementBinder::BindingCompletion> StatementBinder::BindExpressionLoopCore(
    ExpressionId id, BindScope scope) {
  struct RestoreAggregateWork {
    AggregateWorkStorage& storage;
    std::uint32_t saved_depth;
    ~RestoreAggregateWork() noexcept { storage.Truncate(saved_depth); }
  };
  const RestoreAggregateWork restore_agg{.storage = aggregate_work_,
                                         .saved_depth = aggregate_work_.depth()};
  const BindingPurpose purpose = scope.purpose;
  compiler_detail::ContinuationStack<BindingFrame, 4U> pending;
  BindingFrame current{.syntax = id, .scope = scope};
  std::optional<BindingCompletion> child_result;
  while (true) {
    ActivateBindingExpression(current.syntax, current.scope, current.children_have_function);
    auto step =
        child_result.has_value() ? ResumeBinding(current, *child_result) : BeginBinding(current);
    child_result.reset();
    if (!step.has_value()) {
      if (purpose == BindingPurpose::Executable) {
        return std::unexpected(step.error());
      }
      if (CurrentErrorCode() == BindErrorCode::InternalInvariant) {
        return std::unexpected(step.error());
      }
      if (purpose == BindingPurpose::ComparisonNames) {
        static_cast<void>(TakeFailure());
        comparison_names_->failed = true;
      } else {
        ordinary_names_->error = TakeFailure();
      }
      if (std::holds_alternative<FunctionCallExpression>(
              tree_.expression(current.syntax).payload)) {
        step = BindingStep{SuppressedNameFailure{}};
      } else {
        step = BindingStep{AbortedNameWalk{}};
      }
    }
    if (std::holds_alternative<AbortedNameWalk>(*step)) {
      bool recovered = false;
      while (!pending.empty()) {
        if (current.aggregate_work_index != kNoAggregateWork) {
          aggregate_work_.Truncate(current.aggregate_work_index);
        }
        current = pending.Pop();
        if (purpose == BindingPurpose::OrdinaryNames &&
            current.phase == BindingPhase::NameNullOperand) {
          current.nonvalue_child = true;
          child_result = SuppressedNameFailure{};
          recovered = true;
          break;
        }
        if (std::holds_alternative<FunctionCallExpression>(
                tree_.expression(current.syntax).payload)) {
          if (!RecoverFunctionNameAbort(current)) {
            return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                               tree_.expression(current.syntax).span,
                                               "name-resolution function abort has no child list"));
          }
          child_result = SuppressedNameFailure{};
          recovered = true;
          break;
        }
      }
      if (recovered) {
        continue;
      }
      if (purpose == BindingPurpose::OrdinaryNames) {
        ordinary_names_->aborted = true;
        return BindingCompletion{AbortedNameWalk{}};
      }
      if (purpose == BindingPurpose::ComparisonNames) {
        return BindingCompletion{SuppressedNameFailure{}};
      }
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                         tree_.expression(id).span,
                                         "name abort escaped executable binding"));
    }
    if (const auto* child = std::get_if<BindingChild>(&*step); child != nullptr) {
      const BindingChild next = *child;
      const bool cached = !syntax_normalization_.empty() &&
                          syntax_normalization_[next.syntax.value].construction_binding.has_value();
      const auto bind =
          cached ? &StatementBinder::BindExpressionLoop<> : SelectBindingRoot(next.syntax);
      if (purpose == BindingPurpose::Executable && bind != &StatementBinder::BindExpressionLoop<>) {
        ActivateBindingExpression(next.syntax, next.scope);
        auto bound = (this->*bind)(next.syntax, next.scope);
        if (!bound.has_value()) {
          return std::unexpected(bound.error());
        }
        bound = RecordExpressionOrigin(*bound, next.syntax);
        if (!bound.has_value()) {
          return std::unexpected(bound.error());
        }
        current.children_have_function =
            current.children_have_function || ConstructionHasFunction(next.syntax);
        child_result = BindingCompletion{*bound};
        continue;
      }
      pending.Push(std::move(current));
      current = BindingFrame{.syntax = next.syntax, .scope = next.scope};
      continue;
    }
    BindingCompletion completed{SuppressedNameFailure{}};
    if (const auto* bound = std::get_if<BoundExpressionId>(&*step); bound != nullptr) {
      if (auto recorded = RecordExpressionOrigin(*bound, current.syntax); !recorded.has_value()) {
        return std::unexpected(recorded.error());
      }
      completed = *bound;
    } else if (std::holds_alternative<UnmaterializedQuery>(*step)) {
      completed = UnmaterializedQuery{};
    } else {
      completed = SuppressedNameFailure{};
    }
    if (current.aggregate_work_index != kNoAggregateWork) {
      aggregate_work_.Truncate(current.aggregate_work_index);
      current.aggregate_work_index = kNoAggregateWork;
    }
    if (pending.empty()) {
      if (purpose == BindingPurpose::OrdinaryNames) {
        ordinary_names_->aborted = false;
      }
      return completed;
    }
    const bool child_has_function =
        ConstructionHasFunction(current.syntax, current.children_have_function);
    current = pending.Pop();
    current.children_have_function = current.children_have_function || child_has_function;
    child_result = completed;
  }
}

template <BindingPurpose purpose>
BindExpected<StatementBinder::BindingOutput<purpose>> StatementBinder::BindExpressionLoop(
    ExpressionId id, BindScope scope) {
  assert(scope.purpose == purpose);
  const auto completed = BindExpressionLoopCore(id, scope);
  if constexpr (purpose == BindingPurpose::Executable) {
    return RequireBindingValue(completed, tree_.expression(id).span);
  } else {
    return completed;
  }
}

BindExpected<BoundExpressionId> StatementBinder::BindNormalizedExpression(ExpressionId id,
                                                                          BindScope) {
  const Expression& expression = tree_.expression(id);
  if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      literal != nullptr) {
    if (auto validated = ValidateLiteralToken(*literal); !validated.has_value()) {
      return std::unexpected(validated.error());
    }
  }
  return AppendParserConstant(syntax_normalization_[id.value].constant, expression.span,
                              active_on_origin_);
}

bool StatementBinder::IsOrdinaryNameIdentifier(ExpressionId id) const {
  if (!syntax_normalization_.empty() &&
      syntax_normalization_[id.value].constant != ParserConstant::None) {
    return false;
  }
  const auto& expression = tree_.expression(id);
  if (std::holds_alternative<IdentifierExpression>(expression.payload)) {
    return true;
  }
  const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
  return literal != nullptr &&
         (literal->kind == LiteralKind::True || literal->kind == LiteralKind::False ||
          (literal->kind == LiteralKind::String && SpanText(literal->token).starts_with('"')));
}

bool StatementBinder::IsOrdinaryNameNullTest(const BinaryExpression& binary) const {
  if (binary.op != BinaryOperator::Is && binary.op != BinaryOperator::IsNot) {
    return false;
  }
  const auto* literal =
      std::get_if<LiteralExpression>(&ParenthesesTransparentExpression(binary.right).payload);
  return literal != nullptr && literal->kind == LiteralKind::Null;
}

std::optional<ExpressionId> StatementBinder::OrdinaryNameIsRight(
    const BinaryExpression& binary) const {
  if (binary.op != BinaryOperator::Is && binary.op != BinaryOperator::IsNot) {
    return std::nullopt;
  }
  ExpressionId id = binary.right;
  while (true) {
    const auto& payload = tree_.expression(id).payload;
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
    } else if (const auto* collate = std::get_if<CollateExpression>(&payload); collate != nullptr) {
      id = collate->operand;
    } else {
      if (const auto* identifier = std::get_if<IdentifierExpression>(&payload);
          identifier != nullptr && identifier->name.parts.size() != 1U) {
        return std::nullopt;
      }
      if (IsOrdinaryNameIdentifier(id)) {
        return id;
      }
      if (!syntax_normalization_.empty()) {
        const ParserConstant constant = syntax_normalization_[id.value].constant;
        if (constant == ParserConstant::TrueBoolean || constant == ParserConstant::FalseBoolean) {
          return id;
        }
      }
      return std::nullopt;
    }
  }
}

bool StatementBinder::OrdinaryNameCallbackContinues(ExpressionId id) const {
  while (true) {
    if (!syntax_normalization_.empty() &&
        syntax_normalization_[id.value].constant != ParserConstant::None) {
      return false;
    }
    const auto& payload = tree_.expression(id).payload;
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
      continue;
    }
    if (std::holds_alternative<FunctionCallExpression>(payload) ||
        std::holds_alternative<SubqueryExpression>(payload) || IsOrdinaryNameIdentifier(id)) {
      return true;
    }
    const auto* binary = std::get_if<BinaryExpression>(&payload);
    return binary != nullptr &&
           (IsOrdinaryNameNullTest(*binary) || OrdinaryNameIsRight(*binary).has_value());
  }
}

StatementBinder::BindingStepResult StatementBinder::BeginBinding(BindingFrame& frame) {
  const ExpressionId original_syntax = frame.syntax;
  ExpressionId id = original_syntax;
  if (frame.scope.purpose == BindingPurpose::OrdinaryNames && ordinary_names_->error.has_value() &&
      !OrdinaryNameCallbackContinues(id)) {
    return BindingStep{AbortedNameWalk{}};
  }
  while (true) {
    if (!syntax_normalization_.empty()) {
      const auto& norm = syntax_normalization_[id.value];
      if (norm.construction_binding.has_value()) {
        if (norm.construction_binding->value() >= impl_->expressions.size()) {
          return CompleteBinding(
              RejectExpression(BindErrorCode::InternalInvariant, tree_.expression(id).span,
                               "VALUES construction binding is no longer retained"));
        }
        return BindingStep{std::in_place_type<BoundExpressionId>, *norm.construction_binding};
      }
      if (norm.constant != ParserConstant::None) {
        return CompleteBinding(BindNormalizedExpression(id, frame.scope));
      }
    }
    const Expression& expr = tree_.expression(id);
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      id = paren->inner;
      frame.syntax = id;
      continue;
    }
    break;
  }
  if (id != original_syntax) {
    ActivateBindingExpression(id, frame.scope, frame.children_have_function);
  }
  const Expression& expression = tree_.expression(id);
  if (expression.payload.valueless_by_exception()) {
    return CompleteBinding(BindUnsupportedExpression(id, frame.scope));
  }
  return std::visit(
      [&](const auto& payload) -> BindingStepResult {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, LiteralExpression> ||
                      std::is_same_v<Payload, VariableExpression> ||
                      std::is_same_v<Payload, IdentifierExpression>) {
          return CompleteBinding(BindLeafPayload<Payload>(id, frame.scope));
        } else if constexpr (std::is_same_v<Payload, SubqueryExpression>) {
          if (frame.scope.purpose == BindingPurpose::ComparisonNames) {
            comparison_names_->encountered_query = true;
            comparison_names_->encountered_exists =
                comparison_names_->encountered_exists || payload.kind == SubqueryKind::Exists;
            return BindingStep{UnmaterializedQuery{}};
          }
          auto bound = BindLeafPayload<Payload>(id, frame.scope);
          if (!bound.has_value()) {
            return std::unexpected(std::move(bound.error()));
          }
          if (frame.scope.purpose == BindingPurpose::OrdinaryNames &&
              ordinary_names_->error.has_value()) {
            return BindingStep{AbortedNameWalk{}};
          }
          return BindingStep{*bound};
        } else if constexpr (std::is_same_v<Payload, UnaryExpression>) {
          auto literal = BindUnaryLiteral(payload, expression.span);
          if (!literal.has_value()) {
            return std::unexpected(std::move(literal.error()));
          }
          if (literal->has_value()) {
            return BindingStep{std::in_place_type<BoundExpressionId>, **literal};
          }
          frame.phase = BindingPhase::UnaryOperand;
          const ExpressionId operand =
              payload.op == UnaryOperator::Positive || payload.op == UnaryOperator::Negative
                  ? internal::UnaryConstructionOperand(tree_, payload.operand)
                  : payload.operand;
          return DescendBinding(operand, frame.scope);
        } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
          if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
            if (IsOrdinaryNameNullTest(payload)) {
              frame.phase = BindingPhase::NameNullOperand;
              return DescendBinding(payload.left, frame.scope);
            }
            if (const auto right = OrdinaryNameIsRight(payload); right.has_value()) {
              frame.phase = BindingPhase::NameIsRight;
              return DescendBinding(ordinary_names_->error.has_value() ? *right : payload.right,
                                    frame.scope);
            }
          }
          if (payload.op == BinaryOperator::Regexp || payload.op == BinaryOperator::NotRegexp) {
            return CompleteBinding(RejectExpression(BindErrorCode::UnsupportedFeature,
                                                    expression.span,
                                                    "pattern operators are not supported"));
          }
          frame.phase = BindingPhase::BinaryLeft;
          return DescendBinding(payload.left, frame.scope);
        } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
          return BeginFunctionBinding(frame, payload, expression.span);
        } else if constexpr (std::is_same_v<Payload, CollateExpression>) {
          frame.phase = BindingPhase::CollationOperand;
          return DescendBinding(payload.operand, frame.scope);
        } else if constexpr (std::is_same_v<Payload, CastExpression>) {
          frame.phase = BindingPhase::CastOperand;
          return DescendBinding(payload.operand, frame.scope);
        } else if constexpr (std::is_same_v<Payload, NullTestExpression>) {
          frame.phase = BindingPhase::NullTestOperand;
          return DescendBinding(payload.operand, frame.scope);
        } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
          frame.phase = BindingPhase::BetweenOperand;
          return DescendBinding(payload.operand, frame.scope);
        } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
          frame.phase = BindingPhase::CaseChildren;
          frame.next_argument = 0U;
          const auto first = CaseChildSyntax(payload, 0U);
          if (!first.has_value()) {
            return CompleteBinding(RejectExpression(BindErrorCode::InternalInvariant,
                                                    expression.span, "CASE expression is empty"));
          }
          return DescendBinding(*first, frame.scope);
        } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
          frame.phase = BindingPhase::Parenthesized;
          return DescendBinding(payload.inner, frame.scope);
        } else if constexpr (std::is_same_v<Payload, InExpression>) {
          return BeginMembershipBinding(frame, payload, expression.span);
        } else if constexpr (std::is_same_v<Payload, RaiseExpression>) {
          if (trigger_context_ == nullptr ||
              (trigger_context_->old_row == nullptr && trigger_context_->new_row == nullptr)) {
            return CompleteBinding(
                RejectExpression(BindErrorCode::UnsupportedFeature, expression.span,
                                 "RAISE() may only be used within a trigger-program"));
          }
          if (payload.message.has_value()) {
            frame.phase = BindingPhase::RaiseMessage;
            return DescendBinding(*payload.message, frame.scope);
          }
          if (!CanProduceBindingValue(frame)) {
            return CompleteNameBindingWithoutValue();
          }
          return CompleteBinding(FinishRaiseBinding(payload, expression.span, std::nullopt));
        } else {
          return CompleteBinding(BindUnsupportedExpression(id, frame.scope));
        }
      },
      expression.payload);
}

StatementBinder::BindingStepResult StatementBinder::ResumeBinding(
    BindingFrame& frame, const BindingCompletion& completion) {
  const Expression& expression = tree_.expression(frame.syntax);
  const auto* child = std::get_if<BoundExpressionId>(&completion);
  assert(child != nullptr || frame.scope.purpose != BindingPurpose::Executable);
  frame.nonvalue_child = frame.nonvalue_child || child == nullptr;
  switch (frame.phase) {
    case BindingPhase::Parenthesized:
      return child != nullptr ? BindingStep{*child} : CompleteNameBindingWithoutValue();
    case BindingPhase::UnaryOperand:
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      return CompleteBinding(
          AppendBoundUnary(ToBoundUnary(std::get<UnaryExpression>(expression.payload).op), *child,
                           expression.span, ActiveConstruction()));
    case BindingPhase::BinaryLeft:
      if (child != nullptr) {
        frame.left = *child;
      }
      frame.phase = BindingPhase::BinaryRight;
      return DescendBinding(std::get<BinaryExpression>(expression.payload).right, frame.scope);
    case BindingPhase::BinaryRight: {
      const auto& bin = std::get<BinaryExpression>(expression.payload);
      if (bin.escape.has_value()) {
        if (child != nullptr) {
          frame.arguments.push_back(*child);
        }
        frame.phase = BindingPhase::BinaryEscape;
        return DescendBinding(*bin.escape, frame.scope);
      }
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      return CompleteBinding(FinishBinaryBinding(bin, expression.span, frame.left, *child));
    }
    case BindingPhase::BinaryEscape:
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr && !frame.arguments.empty());
      return CompleteBinding(FinishBinaryBinding(std::get<BinaryExpression>(expression.payload),
                                                 expression.span, frame.left,
                                                 frame.arguments.front(), *child));
    case BindingPhase::NameNullOperand:
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      frame.left = *child;
      frame.phase = BindingPhase::BinaryRight;
      return DescendBinding(std::get<BinaryExpression>(expression.payload).right, frame.scope);
    case BindingPhase::NameIsRight:
      if (child == nullptr ||
          (ordinary_names_->error.has_value() && !TruthLiteral(*child).has_value())) {
        return BindingStep{AbortedNameWalk{}};
      }
      frame.left = *child;
      frame.phase = BindingPhase::NameIsLeft;
      return DescendBinding(std::get<BinaryExpression>(expression.payload).left, frame.scope);
    case BindingPhase::NameIsLeft:
      if (!CanProduceBindingValue(frame)) {
        return BindingStep{AbortedNameWalk{}};
      }
      assert(child != nullptr);
      return CompleteBinding(FinishBinaryBinding(std::get<BinaryExpression>(expression.payload),
                                                 expression.span, *child, frame.left));
    case BindingPhase::CollationOperand:
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      return CompleteBinding(FinishCollationBinding(std::get<CollateExpression>(expression.payload),
                                                    expression.span, *child));
    case BindingPhase::CastOperand:
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      return CompleteBinding(
          FinishCastBinding(std::get<CastExpression>(expression.payload), expression.span, *child));
    case BindingPhase::NullTestOperand:
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      return CompleteBinding(FinishNullTestBinding(std::get<NullTestExpression>(expression.payload),
                                                   expression.span, *child));
    case BindingPhase::BetweenOperand:
      if (child != nullptr) {
        frame.arguments.push_back(*child);
      }
      frame.phase = BindingPhase::BetweenLow;
      return DescendBinding(std::get<BetweenExpression>(expression.payload).low, frame.scope);
    case BindingPhase::BetweenLow:
      if (child != nullptr) {
        frame.arguments.push_back(*child);
      }
      frame.phase = BindingPhase::BetweenHigh;
      return DescendBinding(std::get<BetweenExpression>(expression.payload).high, frame.scope);
    case BindingPhase::BetweenHigh:
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      return CompleteBinding(FinishBetweenBinding(std::get<BetweenExpression>(expression.payload),
                                                  expression.span, frame.arguments[0],
                                                  frame.arguments[1], *child));
    case BindingPhase::CaseChildren: {
      const auto& case_expr = std::get<CaseExpression>(expression.payload);
      if (child != nullptr) {
        frame.arguments.push_back(*child);
      }
      ++frame.next_argument;
      if (const auto next = CaseChildSyntax(case_expr, frame.next_argument); next.has_value()) {
        return DescendBinding(*next, frame.scope);
      }
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      return CompleteBinding(
          FinishCaseBinding(case_expr, expression.span, std::move(frame.arguments)));
    }
    case BindingPhase::RaiseMessage: {
      if (!CanProduceBindingValue(frame)) {
        return CompleteNameBindingWithoutValue();
      }
      assert(child != nullptr);
      return CompleteBinding(FinishRaiseBinding(std::get<RaiseExpression>(expression.payload),
                                                expression.span, *child));
    }
    case BindingPhase::MembershipOperand: {
      if (child != nullptr) {
        frame.left = *child;
      }
      const auto& membership = std::get<InExpression>(expression.payload);
      if (frame.membership == InSyntaxForm::EmptyPreserved) {
        if (!CanProduceBindingValue(frame)) {
          return CompleteNameBindingWithoutValue();
        }
        assert(child != nullptr);
        return CompleteBinding(
            FinishInBinding(membership, expression.span, frame.membership, *child, {}));
      }
      frame.arguments.reserve(membership.values.size());
      frame.phase = BindingPhase::MembershipValues;
      return NextMembershipValue(frame, membership, expression.span);
    }
    case BindingPhase::MembershipValues: {
      const auto& membership = std::get<InExpression>(expression.payload);
      if (child != nullptr) {
        frame.arguments.push_back(*child);
      }
      ++frame.next_argument;
      return NextMembershipValue(frame, membership, expression.span);
    }
    case BindingPhase::ScalarArguments:
    case BindingPhase::LazyArguments:
    case BindingPhase::InvalidArguments:
    case BindingPhase::LikelihoodArguments: {
      const auto& call = std::get<FunctionCallExpression>(expression.payload);
      if (child != nullptr) {
        frame.arguments.push_back(*child);
      }
      ++frame.next_argument;
      return frame.next_argument < call.arguments.size()
                 ? DescendBinding(call.arguments[frame.next_argument], frame.scope)
                 : FinishFunctionBinding(frame, call, expression.span);
    }
    case BindingPhase::LikelihoodOperand:
      assert(child != nullptr);
      return CompleteBinding(FinishLikelihoodBinding(
          frame.syntax, std::get<FunctionCallExpression>(expression.payload), expression.span,
          frame.name.value(), *child, frame.probability));
    case BindingPhase::AggregateArguments:
    case BindingPhase::AggregateOrdering:
    case BindingPhase::AggregateFilter:
      return ResumeAggregateBinding(frame, child);
    case BindingPhase::Enter:
      return CompleteBinding(RejectExpression(BindErrorCode::InternalInvariant, expression.span,
                                              "binding continuation has no parent operation"));
  }
  return CompleteBinding(RejectExpression(BindErrorCode::InternalInvariant, expression.span,
                                          "binding continuation phase is invalid"));
}

BindExpected<BoundExpressionId> StatementBinder::AppendExpressionSlow(
    SourceSpan span, BoundExpressionPayload payload, ExpressionProperties properties,
    ExpressionFlagSource flag_source) {
  if (impl_->expressions.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound expression ID overflow"));
  }
  const ConstructionProperties construction =
      flag_source == ExpressionFlagSource::ExplicitProperties
          ? ConstructionProperties{.has_subquery_flag = properties.has_subquery_flag,
                                   .has_function_flag = properties.has_function_flag,
                                   .on_origin = properties.on_origin}
          : ActiveConstruction();
  const BoundExpressionProperties published_properties{
      .affinity = properties.affinity,
      .has_subquery_flag = construction.has_subquery_flag,
      .has_function_flag = construction.has_function_flag,
      .contains_window = properties.contains_window,
      .on_origin = construction.on_origin,
      .collation = properties.collation,
      .has_explicit_collation = properties.explicit_collation,
      .truth_hint = properties.truth_hint,
      .contains_aggregate = properties.contains_aggregate,
      .references_aggregate = properties.references_aggregate,
  };
  const BoundExpressionId id{static_cast<std::uint32_t>(impl_->expressions.size())};
  impl_->expressions.ensure_spare_capacity();
  impl_->expression_origins.ensure_spare_capacity();
  impl_->expressions.emplace_back_unchecked(BoundExpression{
      .span = span,
      .properties = published_properties,
      .payload = std::move(payload),
  });
  impl_->expression_origins.emplace_back_unchecked();
  return id;
}

BindExpected<BoundExpressionId> StatementBinder::AppendLiteralToken(
    const LiteralExpression& literal, SourceSpan span, ExpressionProperties properties) {
  const auto owned = Slice(tree_.source(), literal.token);
  if (!owned.has_value()) {
    return RejectExpression(BindErrorCode::InternalInvariant, literal.token,
                            "literal token is outside its bound source owner");
  }
  return AppendExpression(span, BoundLiteralTokenExpression{.kind = literal.kind, .token = *owned},
                          properties, ExpressionFlagSource::Syntax);
}

BindExpected<BoundExpressionId> StatementBinder::BindLiteral(const LiteralExpression& literal,
                                                             const SourceSpan& span,
                                                             BindScope scope) {
  BindExpected<void> validated = ValidateLiteralToken(literal);
  if (!validated.has_value()) {
    return std::unexpected(validated.error());
  }
  if (literal.kind == LiteralKind::CurrentDate || literal.kind == LiteralKind::CurrentTime ||
      literal.kind == LiteralKind::CurrentTimestamp) {
    ExpressionProperties properties;
    properties.has_function_flag = true;
    return AppendExpression(span, BoundCurrentTimeExpression{.kind = literal.kind}, properties,
                            ExpressionFlagSource::Syntax);
  }
  const std::string_view token = SpanText(literal.token);
  if (literal.kind == LiteralKind::True || literal.kind == LiteralKind::False) {
    BindExpected<std::optional<BoundExpressionId>> resolved = ResolveSingleName(token, span, scope);
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
    }
    if (resolved->has_value()) {
      return **resolved;
    }
    return AppendBooleanConstant(literal.kind == LiteralKind::True, span, active_on_origin_);
  }
  if (literal.kind == LiteralKind::String && !token.empty() && token.front() == '"') {
    BindExpected<std::string> name = Dequote(literal.token);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    BindExpected<std::optional<BoundExpressionId>> resolved = ResolveSingleName(*name, span, scope);
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
    }
    if (resolved->has_value()) {
      return **resolved;
    }
    if (!options_.enable_double_quoted_strings) {
      return NoSuchColumn(span);
    }
    if (active_value_required_) {
      return AppendExpression(span,
                              BoundLiteralExpression{.value = SqlValue::Text(std::move(*name))}, {},
                              ExpressionFlagSource::Syntax);
    }
  }

  ExpressionProperties properties;
  if (literal.kind == LiteralKind::Integer) {
    properties.truth_hint = IntegerLiteralTruthHint(token);
  }
  if (!active_value_required_ && IsValueLiteralKind(literal.kind)) {
    return AppendLiteralToken(literal, span, properties);
  }
  auto value = MaterializeLiteralValue(literal.kind, token, literal.token);
  if (!value.has_value()) {
    return std::unexpected(value.error());
  }
  if (detached_syntax_tree_ &&
      (literal.kind == LiteralKind::Integer || literal.kind == LiteralKind::Real)) {
    return AppendLiteralToken(literal, span, properties);
  }
  const bool numeric = literal.kind == LiteralKind::Integer || literal.kind == LiteralKind::Real;
  return AppendExpression(
      span,
      BoundLiteralExpression{
          .value = std::move(*value),
          .numeric_token_kind = numeric ? std::optional{literal.kind} : std::nullopt,
      },
      properties, ExpressionFlagSource::Syntax);
}

BindExpected<void> StatementBinder::ValidateLiteralToken(const LiteralExpression& literal,
                                                         bool allow_default_name) const {
  return ValidateLiteralToken(tree_, literal, allow_default_name);
}

BindExpected<void> StatementBinder::ValidateLiteralToken(const SyntaxTree& tree,
                                                         const LiteralExpression& literal,
                                                         bool allow_default_name) const {
  const std::string_view token = SpanText(tree, literal.token);
  const bool bare_default = allow_default_name && literal.kind == LiteralKind::String &&
                            !IsQuotedToken(token) && IsBareDefaultNameToken(token);
  if (!bare_default && !LiteralTokenMatchesKind(literal.kind, token)) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, literal.token,
                    "literal token does not match its AST kind: " + std::string{token}));
  }
  return {};
}

BindExpected<BoundExpressionId> StatementBinder::BindVariable(ExpressionId id,
                                                              const VariableExpression&,
                                                              const SourceSpan& span) {
  if (id.value >= parameter_bindings_.size() || !parameter_bindings_[id.value].has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "parameter was not assigned"));
  }
  const BoundParameterId parameter = parameter_bindings_[id.value].value_or(BoundParameterId{0});
  return AppendExpression(span, BoundParameterExpression{.parameter = parameter}, {},
                          ExpressionFlagSource::Syntax);
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::BindUnaryLiteral(
    const UnaryExpression& unary, SourceSpan span) {
  if (unary.op == UnaryOperator::Negative) {
    if (const LiteralExpression* literal = internal::UnaryNumericLiteral(tree_, unary.operand);
        literal != nullptr && literal->kind == LiteralKind::Integer) {
      BindExpected<void> validated = ValidateLiteralToken(*literal);
      if (!validated.has_value()) {
        return std::unexpected(validated.error());
      }
      if (IsSignedMinimumMagnitude(SpanText(literal->token))) {
        auto value =
            MaterializeLiteralValue(literal->kind, SpanText(literal->token), literal->token, true);
        if (!value.has_value()) {
          return std::unexpected(value.error());
        }
        auto bound = AppendExpression(span, BoundLiteralExpression{.value = std::move(*value)}, {},
                                      ExpressionFlagSource::Syntax);
        if (!bound.has_value()) {
          return std::unexpected(bound.error());
        }
        return std::optional<BoundExpressionId>{*bound};
      }
      if (active_value_required_ && IsHexadecimalLiteral(SpanText(literal->token))) {
        const std::string stripped = StripNumericUnderscores(SpanText(literal->token));
        std::string_view digits{stripped};
        digits.remove_prefix(2);
        while (!digits.empty() && digits.front() == '0') {
          digits.remove_prefix(1);
        }
        if (digits.size() > 16U) {
          return std::unexpected(
              BinderError(BindErrorCode::InvalidLiteral, span,
                          "hex literal too big: " + std::string{SpanText(span)}));
        }
      }
    }
  }
  return std::optional<BoundExpressionId>{};
}

BindExpected<BoundExpressionId> StatementBinder::AppendBoundUnary(
    BoundUnaryOperation operation, BoundExpressionId operand, SourceSpan span,
    ConstructionProperties construction) {
  ExpressionProperties properties;
  const ExpressionProperties child = Properties(operand);
  properties.contains_aggregate = child.contains_aggregate;
  properties.references_aggregate = child.references_aggregate;
  properties.contains_window = child.contains_window;
  if (operation == BoundUnaryOperation::Positive) {
    properties = child;
    properties.affinity = TypeAffinity::None;
    properties.truth_hint = BoundTruthHint::None;
  } else if (child.explicit_collation) {
    properties.collation = child.collation;
    properties.explicit_collation = true;
  }
  properties.has_subquery_flag = construction.has_subquery_flag;
  properties.has_function_flag = construction.has_function_flag;
  properties.on_origin = construction.on_origin;
  return AppendExpression(span,
                          BoundUnaryExpression{
                              .operation = operation,
                              .operand = operand,
                          },
                          properties, ExpressionFlagSource::ExplicitProperties);
}

BindExpected<BoundExpressionId> StatementBinder::AppendBoundComparison(
    SqlComparison comparison, BoundExpressionId left, BoundExpressionId right, SourceSpan span,
    ConstructionProperties construction) {
  auto collation = SelectComparisonCollation(std::array{left, right}, span);
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  auto properties = PropagatedExplicitProperties(std::array{left, right});
  properties.has_subquery_flag = construction.has_subquery_flag;
  properties.has_function_flag = construction.has_function_flag;
  properties.on_origin = construction.on_origin;
  return AppendExpression(span,
                          BoundComparisonExpression{
                              .comparison = comparison,
                              .affinity = SelectComparisonAffinity(Properties(left).affinity,
                                                                   Properties(right).affinity),
                              .collation = *collation,
                              .left = left,
                              .right = right,
                          },
                          properties, ExpressionFlagSource::ExplicitProperties);
}

BindExpected<BoundExpressionId> StatementBinder::AppendBoundBinary(
    BoundBinaryOperation operation, BoundExpressionId left, BoundExpressionId right,
    SourceSpan span, ConstructionProperties construction) {
  auto properties = PropagatedExplicitProperties(std::array{left, right});
  properties.has_subquery_flag = construction.has_subquery_flag;
  properties.has_function_flag = construction.has_function_flag;
  properties.on_origin = construction.on_origin;
  return AppendExpression(span,
                          BoundBinaryExpression{
                              .operation = operation,
                              .left = left,
                              .right = right,
                          },
                          properties, ExpressionFlagSource::ExplicitProperties);
}

BindExpected<BoundExpressionId> StatementBinder::FinishBinaryBinding(
    const BinaryExpression& binary, SourceSpan span, BoundExpressionId left,
    BoundExpressionId right, std::optional<BoundExpressionId> escape) {
  if (binary.op == BinaryOperator::JsonExtract || binary.op == BinaryOperator::JsonExtractText) {
    const std::string_view fn_name = binary.op == BinaryOperator::JsonExtractText ? "->>" : "->";
    auto resolved = environment_.functions().Resolve(fn_name, 2U);
    if (!resolved.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchFunction, span,
                                               std::string{resolved.error().message()}));
    }
    auto bound_function = InternFunction(**resolved, span);
    if (!bound_function.has_value()) {
      return std::unexpected(bound_function.error());
    }
    auto collation = InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    const ExpressionProperties properties = PropagatedExplicitProperties(std::array{left, right});
    return AppendExpression(span,
                            BoundScalarCallExpression{
                                .function = *bound_function,
                                .collation = *collation,
                                .arguments = {left, right},
                            },
                            properties, ExpressionFlagSource::Syntax);
  }
  if (binary.op == BinaryOperator::Like || binary.op == BinaryOperator::NotLike ||
      binary.op == BinaryOperator::Glob || binary.op == BinaryOperator::NotGlob ||
      binary.op == BinaryOperator::Match || binary.op == BinaryOperator::NotMatch) {
    const bool is_glob = binary.op == BinaryOperator::Glob || binary.op == BinaryOperator::NotGlob;
    const bool is_match =
        binary.op == BinaryOperator::Match || binary.op == BinaryOperator::NotMatch;
    const bool negated = binary.op == BinaryOperator::NotLike ||
                         binary.op == BinaryOperator::NotGlob ||
                         binary.op == BinaryOperator::NotMatch;
    const std::string_view fn_name = is_match ? "match" : (is_glob ? "glob" : "like");
    const std::size_t arity = (!is_glob && !is_match && escape.has_value()) ? 3U : 2U;
    auto resolved = environment_.functions().Resolve(fn_name, arity);
    if (!resolved.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchFunction, span,
                                               std::string{resolved.error().message()}));
    }
    auto bound_function = InternFunction(**resolved, span);
    if (!bound_function.has_value()) {
      return std::unexpected(bound_function.error());
    }
    auto collation = InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    std::vector<BoundExpressionId> call_args = {right, left};
    ExpressionProperties properties = PropagatedExplicitProperties(std::array{left, right});
    if (arity == 3U && escape.has_value()) {
      call_args.push_back(*escape);
      properties = PropagatedExplicitProperties(std::array{left, right, *escape});
    }
    auto call = AppendExpression(span,
                                 BoundScalarCallExpression{
                                     .function = *bound_function,
                                     .collation = *collation,
                                     .arguments = std::move(call_args),
                                 },
                                 properties, ExpressionFlagSource::Syntax);
    if (!call.has_value() || !negated) {
      return call;
    }
    return AppendBoundUnary(BoundUnaryOperation::LogicalNot, *call, span, ActiveConstruction());
  }
  if (binary.op == BinaryOperator::Is || binary.op == BinaryOperator::IsNot) {
    if (const std::optional<bool> truth = TruthLiteral(right); truth.has_value()) {
      return AppendExpression(
          span,
          BoundTruthTestExpression{
              .operand = left,
              .expected = *truth ? BoundTruthValue::True : BoundTruthValue::False,
              .negated = binary.op == BinaryOperator::IsNot,
          },
          PropagatedExplicitProperties(std::array{left, right}), ExpressionFlagSource::Syntax);
    }
    if (IsDirectNullLiteral(right)) {
      BindExpected<BoundCollationId> collation = InternCollation("BINARY", span);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      ExpressionProperties properties = PropagatedExplicitProperties(std::array{left, right});
      if (IsParserFoldedNullTestOperand(binary.left)) {
        properties.truth_hint = binary.op == BinaryOperator::Is ? BoundTruthHint::AlwaysFalse
                                                                : BoundTruthHint::AlwaysTrue;
      }
      return AppendExpression(span,
                              BoundComparisonExpression{
                                  .comparison = ToSqlComparison(binary.op),
                                  .affinity = TypeAffinity::None,
                                  .collation = *collation,
                                  .left = left,
                                  .right = right,
                              },
                              properties, ExpressionFlagSource::Syntax);
    }
  }
  if (IsComparisonOperation(binary.op)) {
    return AppendBoundComparison(ToSqlComparison(binary.op), left, right, span,
                                 ActiveConstruction());
  }
  return AppendBoundBinary(ToBoundBinary(binary.op), left, right, span, ActiveConstruction());
}

BindExpected<BoundExpressionId> StatementBinder::AppendBooleanConstant(
    bool value, SourceSpan span, std::optional<BoundOnOrigin> on_origin) {
  return AppendParserConstant(value ? ParserConstant::TrueBoolean : ParserConstant::FalseBoolean,
                              span, on_origin);
}

BindExpected<BoundExpressionId> StatementBinder::AppendParserConstant(
    ParserConstant constant, SourceSpan span, std::optional<BoundOnOrigin> on_origin) {
  if (constant == ParserConstant::None) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "parser constant annotation is absent"));
  }
  const bool value =
      constant == ParserConstant::TrueInteger || constant == ParserConstant::TrueBoolean;
  const ExpressionProperties properties{
      .on_origin = on_origin,
      .collation = std::nullopt,
      .truth_hint = value ? BoundTruthHint::AlwaysTrue : BoundTruthHint::AlwaysFalse};
  return AppendExpression(
      span,
      BoundLiteralExpression{.value = SqlValue::Integer(value ? 1 : 0),
                             .boolean_keyword = constant == ParserConstant::TrueBoolean ||
                                                constant == ParserConstant::FalseBoolean},
      properties, ExpressionFlagSource::ExplicitProperties);
}

ExpressionProperties StatementBinder::Properties(BoundExpressionId id) const noexcept {
  const BoundExpressionProperties& properties = impl_->expressions[id.value()].properties;
  return ExpressionProperties{
      .affinity = properties.affinity,
      .has_subquery_flag = properties.has_subquery_flag,
      .has_function_flag = properties.has_function_flag,
      .on_origin = properties.on_origin,
      .collation = properties.collation,
      .explicit_collation = properties.has_explicit_collation,
      .truth_hint = properties.truth_hint,
      .contains_aggregate = properties.contains_aggregate,
      .references_aggregate = properties.references_aggregate,
      .contains_window = properties.contains_window,
  };
}

ExpressionProperties StatementBinder::PropagatedExplicitProperties(
    std::span<const BoundExpressionId> expressions) const noexcept {
  ExpressionProperties result;
  for (const BoundExpressionId expression : expressions) {
    PropagateExplicitProperties(result, Properties(expression));
  }
  return result;
}

void StatementBinder::PropagateExplicitProperties(ExpressionProperties& result,
                                                  const ExpressionProperties& properties) noexcept {
  result.contains_aggregate = result.contains_aggregate || properties.contains_aggregate;
  result.references_aggregate = result.references_aggregate || properties.references_aggregate;
  result.contains_window = result.contains_window || properties.contains_window;
  if (!result.explicit_collation && properties.explicit_collation) {
    result.collation = properties.collation;
    result.explicit_collation = true;
  }
}

BindExpected<std::optional<BoundCollationId>> StatementBinder::InternOptionalCollation(
    std::string_view name, SourceSpan span) {
  if (name.empty()) {
    return std::optional<BoundCollationId>{};
  }
  BindExpected<BoundCollationId> id = InternCollation(name, span);
  if (!id.has_value()) {
    return std::unexpected(id.error());
  }
  return std::optional<BoundCollationId>{*id};
}

BindExpected<BoundCollationId> StatementBinder::InternCollation(std::string_view name,
                                                                SourceSpan span) {
  const bool is_binary = (name == "BINARY") || NamesEqual(name, "BINARY");
  if (is_binary && binary_collation_id_.has_value()) {
    return *binary_collation_id_;
  }
  RetainRegisteredCollations();
  for (std::size_t index = 0; index < impl_->collations.size(); ++index) {
    if (NamesEqual(impl_->collations[index].name, name)) {
      const BoundCollationId found{static_cast<std::uint32_t>(index)};
      if (is_binary) {
        binary_collation_id_ = found;
      }
      return found;
    }
  }
  if (impl_->collations.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound collation ID overflow"));
  }
  const BoundCollationId id{static_cast<std::uint32_t>(impl_->collations.size())};
  impl_->collations.push_back(BoundCollation{.name = std::string{name}});
  if (is_binary) {
    binary_collation_id_ = id;
  }
  return id;
}

BindExpected<void> StatementBinder::RequireRegisteredCollation(BoundCollationId id,
                                                               SourceSpan span) const {
  if (id.value() >= impl_->collations.size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "required collation identity is invalid"));
  }
  if (binary_collation_id_.has_value() && id == *binary_collation_id_) {
    return {};
  }
  const std::string& name = impl_->collations[id.value()].name;
  if (FindRegisteredCollation(name) == nullptr) {
    return std::unexpected(
        BinderError(BindErrorCode::NoSuchCollation, span, "no such collation sequence: " + name));
  }
  return {};
}

BindExpected<void> StatementBinder::RequireCollation(BoundCollationId id, SourceSpan span) const {
  if (binding_only_ || !active_value_required_) {
    return {};
  }
  auto required = RequireRegisteredCollation(id, span);
  if (!required.has_value() && CurrentErrorCode() == BindErrorCode::NoSuchCollation) {
    MarkCurrentErrorValueRequirement();
  }
  return required;
}

BindExpected<BoundCollationId> StatementBinder::SelectComparisonCollation(
    const std::array<BoundExpressionId, 2>& operands, SourceSpan span) {
  const std::array<ExpressionProperties, 2> properties{
      Properties(operands[0]),
      Properties(operands[1]),
  };
  std::optional<BoundCollationId> selected;
  for (const ExpressionProperties& candidate : properties) {
    if (candidate.explicit_collation) {
      selected = candidate.collation;
      break;
    }
  }
  if (!selected.has_value()) {
    for (const ExpressionProperties& candidate : properties) {
      if (candidate.collation.has_value()) {
        selected = candidate.collation;
        break;
      }
    }
  }
  if (!selected.has_value()) {
    BindExpected<BoundCollationId> binary = InternCollation("BINARY", span);
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    selected = *binary;
  }
  BindExpected<void> required = RequireCollation(*selected, span);
  if (!required.has_value()) {
    return std::unexpected(required.error());
  }
  return *selected;
}

template BindExpected<StatementBinder::BindingOutput<BindingPurpose::Executable>>
StatementBinder::BindExpression<BindingPurpose::Executable>(ExpressionId, BindScope, std::size_t);
template BindExpected<StatementBinder::BindingOutput<BindingPurpose::ComparisonNames>>
StatementBinder::BindExpression<BindingPurpose::ComparisonNames>(ExpressionId, BindScope,
                                                                 std::size_t);
template BindExpected<StatementBinder::BindingOutput<BindingPurpose::Executable>>
    StatementBinder::BindExpressionLoop<BindingPurpose::Executable>(ExpressionId, BindScope);
template BindExpected<StatementBinder::BindingOutput<BindingPurpose::ComparisonNames>>
    StatementBinder::BindExpressionLoop<BindingPurpose::ComparisonNames>(ExpressionId, BindScope);
template BindExpected<StatementBinder::BindingOutput<BindingPurpose::OrdinaryNames>>
    StatementBinder::BindExpressionLoop<BindingPurpose::OrdinaryNames>(ExpressionId, BindScope);

}  // namespace modern_sqlite::binder_detail
