#include "physical_plan_internal.hpp"

namespace modern_sqlite::optimizer_detail {

bool ExpressionDependsOnSourceSlow(std::span<const BoundExpression> expressions,
                                   std::span<const BoundSourceColumn> source_columns,
                                   const BoundSelect* owner,
                                   std::span<const BoundQueryCapture> captures,
                                   BoundExpressionId id) {
  const auto is_captured = [&](BoundSourceId source) noexcept -> bool {
    for (const BoundQueryCapture& dependency : captures) {
      const auto* capture = std::get_if<BoundSourceCapture>(&dependency);
      if (capture != nullptr && capture->identity.source == source) {
        return true;
      }
    }
    return false;
  };
  const auto lookup =
      [owner](BoundQueryId query_id) noexcept -> std::optional<std::span<const BoundQueryCapture>> {
    if (owner != nullptr && query_id.value() < owner->query_count()) {
      return owner->query(query_id).captures;
    }
    return std::nullopt;
  };
  bool depends = false;
  auto visitor = [&](BoundSourceId source) { depends = depends || !is_captured(source); };
  return !binder_detail::VisitSourceOwners(expressions, source_columns, id, lookup, visitor) ||
         depends;
}

std::optional<SourceMask> ExpressionSourceMaskSlow(
    std::span<const BoundExpression> expressions, std::span<const BoundSourceColumn> source_columns,
    const BoundSelect* owner, std::span<const BoundQueryCapture> captures,
    std::span<const BoundTableSource> sources, BoundExpressionId id) {
  const auto is_captured = [&](BoundSourceId source) noexcept -> bool {
    for (const BoundQueryCapture& dependency : captures) {
      const auto* capture = std::get_if<BoundSourceCapture>(&dependency);
      if (capture != nullptr && capture->identity.source == source) {
        return true;
      }
    }
    return false;
  };
  const auto lookup =
      [owner](BoundQueryId query_id) noexcept -> std::optional<std::span<const BoundQueryCapture>> {
    if (owner != nullptr && query_id.value() < owner->query_count()) {
      return owner->query(query_id).captures;
    }
    return std::nullopt;
  };
  SourceMask mask = 0;
  bool valid = true;
  auto visitor = [&](BoundSourceId source) {
    if (is_captured(source)) {
      return;
    }
    const auto position = SourcePosition(sources, source);
    if (!position.has_value()) {
      valid = false;
    } else {
      mask |= SourceBit(*position);
    }
  };
  if (!binder_detail::VisitSourceOwners(expressions, source_columns, id, lookup, visitor) ||
      !valid) {
    return std::nullopt;
  }
  return mask;
}

bool ExpressionIsDeterministicSlow(std::span<const BoundExpression> expressions,
                                   std::span<const BoundScalarFunction> functions,
                                   BoundExpressionId id) {
  struct Frame {
    BoundExpressionId expression;
    std::size_t next_child = 0;
  };
  compiler_detail::ContinuationStack<Frame, 8U> pending;
  Frame current{.expression = id};
  while (true) {
    if (current.expression.value() >= expressions.size()) {
      return false;
    }
    const BoundExpression& expression = expressions[current.expression.value()];
    if (current.next_child == 0U) {
      bool allowed = false;
      switch (BoundExpressionKindOf(expression)) {
        case BoundExpressionKind::Literal:
        case BoundExpressionKind::LiteralToken:
        case BoundExpressionKind::Column:
        case BoundExpressionKind::RowId:
        case BoundExpressionKind::Parameter:
        case BoundExpressionKind::Unary:
        case BoundExpressionKind::TruthTest:
        case BoundExpressionKind::Likelihood:
        case BoundExpressionKind::Collate:
        case BoundExpressionKind::Cast:
        case BoundExpressionKind::Affinity:
        case BoundExpressionKind::Binary:
        case BoundExpressionKind::Comparison:
        case BoundExpressionKind::Between:
        case BoundExpressionKind::Case:
        case BoundExpressionKind::AliasReference:
        case BoundExpressionKind::Coalesce:
        case BoundExpressionKind::Conditional:
          allowed = true;
          break;
        case BoundExpressionKind::In:
          allowed = !std::get<BoundInExpression>(expression.payload).query.has_value();
          break;
        case BoundExpressionKind::ScalarCall: {
          const auto& call = std::get<BoundScalarCallExpression>(expression.payload);
          allowed = call.function.value() < functions.size() &&
                    functions[call.function.value()].deterministic;
          break;
        }
        case BoundExpressionKind::AggregateCall:
        case BoundExpressionKind::WindowCall:
        case BoundExpressionKind::Subquery:
        case BoundExpressionKind::CurrentTime:
        case BoundExpressionKind::Raise:
          allowed = false;
          break;
      }
      if (!allowed) {
        return false;
      }
    }
    const auto child = binder_detail::OrdinaryExpressionChild(expression, current.next_child);
    if (child.has_value()) {
      ++current.next_child;
      if (binder_detail::OrdinaryExpressionChild(expression, current.next_child).has_value()) {
        pending.Push(Frame{current});
      }
      current = Frame{.expression = *child};
    } else if (pending.empty()) {
      return true;
    } else {
      current = pending.Pop();
    }
  }
}

namespace {

class NativeNonNullRowProof final {
 public:
  NativeNonNullRowProof(OptimizerErrorSlot& error_slot, const BoundQueryView& bound,
                        const BoundSelectCore& core, std::span<const SourceJoinKind> joins,
                        BoundSourceId source, bool right)
      : error_slot_(error_slot),
        bound_(bound),
        core_(core),
        joins_(joins),
        source_(source),
        right_(right) {}

  [[nodiscard]] OptimizerExpected<bool> Run() {
    // Native append is left-associated; later roots enter walker state.
    bool first = true;
    const auto test = [&](BoundExpressionId id) {
      const bool proved = Evaluate(id, first ? State::Root : State::Walker);
      first = false;
      return proved;
    };
    bool proved = core_.pre_having_where.has_value() && test(*core_.pre_having_where);
    for (const auto& source : core_.table_sources) {
      if (proved || error_slot_.error.has_value()) {
        break;
      }
      if (source.on.has_value()) {
        proved = test(*source.on);
      }
    }
    if (error_slot_.error.has_value()) {
      return std::unexpected(OptimizeFailure{});
    }
    return proved;
  }

 private:
  enum class State : std::uint8_t { Root, AndTail, Walker };

  struct Continuation {
    BoundExpressionId right;
    State state;
    bool requires_both;
  };

  [[nodiscard]] const BoundExpression* Get(BoundExpressionId id) {
    if (!IsValidExpressionId(bound_, id)) {
      static_cast<void>(
          RecordInvariantFailure(error_slot_, "native null-row proof has an invalid expression"));
      return nullptr;
    }
    return &bound_.expression(id);
  }

  [[nodiscard]] bool Evaluate(BoundExpressionId id, State state) {
    continuations_.clear();
    std::optional<bool> result;
    while (true) {
      if (!result.has_value()) {
        const auto* expression = Get(id);
        if (expression == nullptr) {
          return false;
        }
        const auto& payload = expression->payload;
        if (state == State::Root) {
          if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
              alias != nullptr) {
            id = alias->target;
            continue;
          }
          if (const auto* collate = std::get_if<BoundCollateExpression>(&payload);
              collate != nullptr) {
            id = collate->operand;
            continue;
          }
          if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&payload);
              likelihood != nullptr && likelihood->probability.has_value()) {
            id = likelihood->operand;
            continue;
          }
          if (const auto* comparison = std::get_if<BoundComparisonExpression>(&payload);
              comparison != nullptr && comparison->comparison == SqlComparison::IsNot) {
            const auto* right = Get(comparison->right);
            if (right == nullptr) {
              return false;
            }
            if (const auto* literal = std::get_if<BoundLiteralExpression>(&right->payload);
                literal != nullptr && literal->value.type() == SqlValueType::Null) {
              id = comparison->left;
              state = State::Walker;
              continue;
            }
          }
          state = State::AndTail;
          continue;
        }
        if (state == State::AndTail) {
          if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
              alias != nullptr) {
            id = alias->target;
            continue;
          }
          if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload);
              binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
            continuations_.push_back(Continuation{
                .right = binary->right, .state = State::AndTail, .requires_both = false});
            id = binary->left;
            state = State::Root;
            continue;
          }
          state = State::Walker;
          continue;
        }
        bool excluded = false;
        if (const auto origin = expression->properties.on_origin; origin.has_value()) {
          const auto ordinal = origin->source_ordinal();
          if (ordinal == 0U || ordinal >= joins_.size()) {
            static_cast<void>(RecordInvariantFailure(
                error_slot_, "native null-row proof has an invalid ON owner"));
            return false;
          }
          const auto declared = core_.table_sources[ordinal].join;
          excluded = right_ || origin->IsOuter(SourceJoinPreservesLeft(declared) ||
                                                   SourceJoinPreservesRight(declared),
                                               SourceJoinPreservesLeft(joins_[ordinal]) ||
                                                   SourceJoinPreservesRight(joins_[ordinal]));
        }
        const bool pruned = excluded || std::holds_alternative<BoundLiteralExpression>(payload) ||
                            std::holds_alternative<BoundLiteralTokenExpression>(payload) ||
                            std::holds_alternative<BoundParameterExpression>(payload) ||
                            std::holds_alternative<BoundCurrentTimeExpression>(payload) ||
                            std::holds_alternative<BoundRaiseExpression>(payload) ||
                            std::holds_alternative<BoundScalarCallExpression>(payload) ||
                            std::holds_alternative<BoundCoalesceExpression>(payload) ||
                            std::holds_alternative<BoundConditionalExpression>(payload) ||
                            std::holds_alternative<BoundCaseExpression>(payload) ||
                            std::holds_alternative<BoundLikelihoodExpression>(payload) ||
                            std::holds_alternative<BoundTruthTestExpression>(payload) ||
                            std::holds_alternative<BoundSubqueryExpression>(payload) ||
                            std::holds_alternative<BoundAggregateCallExpression>(payload);
        if (pruned) {
          result = false;
        } else if (const auto leaf =
                       BoundSourceLeafIdentityOf(*expression, bound_.source_columns());
                   leaf.has_value()) {
          result = leaf->source == source_;
        } else if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload);
                   binary != nullptr) {
          const bool both = binary->operation == BoundBinaryOperation::LogicalAnd ||
                            binary->operation == BoundBinaryOperation::LogicalOr;
          continuations_.push_back(
              Continuation{.right = binary->right, .state = State::Walker, .requires_both = both});
          id = binary->left;
          continue;
        } else if (const auto* comparison = std::get_if<BoundComparisonExpression>(&payload);
                   comparison != nullptr) {
          if (comparison->comparison == SqlComparison::Is ||
              comparison->comparison == SqlComparison::IsNot) {
            result = false;
          } else {
            continuations_.push_back(Continuation{
                .right = comparison->right, .state = State::Walker, .requires_both = false});
            id = comparison->left;
            continue;
          }
        } else if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
                   unary != nullptr) {
          id = unary->operand;
          continue;
        } else if (const auto* collate = std::get_if<BoundCollateExpression>(&payload);
                   collate != nullptr) {
          id = collate->operand;
          continue;
        } else if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
          id = cast->operand;
          continue;
        } else if (const auto* aff = std::get_if<BoundAffinityExpression>(&payload);
                   aff != nullptr) {
          id = aff->operand;
          continue;
        } else if (const auto* between = std::get_if<BoundBetweenExpression>(&payload);
                   between != nullptr) {
          id = between->operand;
          continue;
        } else if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
                   alias != nullptr) {
          id = alias->target;
          continue;
        } else if (const auto* in = std::get_if<BoundInExpression>(&payload); in != nullptr) {
          if (in->query.has_value() || in->values.empty()) {
            result = false;
          } else {
            id = in->operand;
            continue;
          }
        } else if (std::holds_alternative<BoundColumnExpression>(payload) ||
                   std::holds_alternative<BoundRowIdExpression>(payload)) {
          static_cast<void>(RecordInvariantFailure(
              error_slot_, "native null-row proof has an invalid source leaf"));
          return false;
        } else {
          static_cast<void>(RecordInvariantFailure(
              error_slot_, "native null-row proof has an unmapped expression"));
          return false;
        }
      }
      if (!result.has_value()) {
        static_cast<void>(RecordInvariantFailure(
            error_slot_, "native null-row proof has no continuation result"));
        return false;
      }
      if (continuations_.empty()) {
        return *result;
      }
      const Continuation continuation = continuations_.back();
      continuations_.pop_back();
      const bool complete = continuation.requires_both ? !*result : *result;
      if (!complete) {
        id = continuation.right;
        state = continuation.state;
        result.reset();
      }
    }
  }

  OptimizerErrorSlot& error_slot_;
  const BoundQueryView& bound_;
  const BoundSelectCore& core_;
  std::span<const SourceJoinKind> joins_;
  BoundSourceId source_;
  bool right_;
  std::vector<Continuation> continuations_{};
};

[[nodiscard]] std::optional<BoundSourceLeafIdentity> LoopOperandIdentity(
    const BoundQueryView& bound, BoundExpressionId expression) {
  expression = TransparentRowIdOperandId(bound, expression);
  return IsValidExpressionId(bound, expression)
             ? BoundSourceLeafIdentityOf(bound.expression(expression), bound.source_columns())
             : std::nullopt;
}

[[nodiscard]] bool IsUnionLimitOne(const BoundQueryView& bound_select) {
  return BoundQueryHasSingleRowDemand(bound_select.query(), bound_select.expressions());
}

[[nodiscard]] bool IsSetBarrier(CompoundOperator operation) noexcept {
  return operation == CompoundOperator::Except || operation == CompoundOperator::Intersect;
}

[[nodiscard]] bool TermIsEquivalence(const BoundQueryView& bound, const BoundSelectCore& core,
                                     std::span<const SourceJoinKind> joins,
                                     const ReadPredicateTerm& term) {
  const BoundExpression& expression =
      bound.expression(TransparentPredicateId(bound, term.predicate));
  const auto* comparison = std::get_if<BoundComparisonExpression>(&expression.payload);
  if (comparison == nullptr || term.outer_on || expression.properties.has_explicit_collation ||
      (comparison->comparison != SqlComparison::Equal &&
       comparison->comparison != SqlComparison::Is) ||
      (comparison->comparison == SqlComparison::Is && !core.table_sources.empty() &&
       SourceIsLeftOfRightJoin(joins, 0U))) {
    return false;
  }
  const auto left = TransparentRowIdOperandId(bound, comparison->left);
  const auto right = TransparentRowIdOperandId(bound, comparison->right);
  if (!BoundSourceLeafIdentityOf(bound.expression(left), bound.source_columns()).has_value() ||
      !BoundSourceLeafIdentityOf(bound.expression(right), bound.source_columns()).has_value()) {
    return false;
  }
  const auto& left_properties = bound.expression(left).properties;
  const auto& right_properties = bound.expression(right).properties;
  if (left_properties.affinity != right_properties.affinity &&
      (!IsNumericIndexAffinity(left_properties.affinity) ||
       !IsNumericIndexAffinity(right_properties.affinity))) {
    return false;
  }
  const auto collation = [&](const BoundExpressionProperties& properties) {
    return properties.collation.has_value()
               ? std::string_view{bound.collations()[properties.collation->value()].name}
               : std::string_view{"BINARY"};
  };
  return CatalogNamesEqual(collation(left_properties), collation(right_properties));
}

[[nodiscard]] bool IsSafeOrToInOperand(const BoundQueryView& bound, BoundExpressionId id) noexcept {
  while (IsValidExpressionId(bound, id)) {
    const auto& payload = bound.expression(id).payload;
    if (std::holds_alternative<BoundLiteralExpression>(payload) ||
        std::holds_alternative<BoundLiteralTokenExpression>(payload) ||
        std::holds_alternative<BoundParameterExpression>(payload) ||
        std::holds_alternative<BoundColumnExpression>(payload) ||
        std::holds_alternative<BoundRowIdExpression>(payload)) {
      return true;
    }
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      id = alias->target;
      continue;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&payload); collate != nullptr) {
      id = collate->operand;
      continue;
    }
    return false;
  }
  return false;
}

[[nodiscard]] std::optional<LikePrefixConstraint> ExtractLikePrefixConstraint(
    const BoundQueryView& bound, const BoundSelectCore& core, BoundExpressionId transparent) {
  const auto* call = std::get_if<BoundScalarCallExpression>(&bound.expression(transparent).payload);
  if (call == nullptr || call->arguments.size() != 2U ||
      call->function.value() >= bound.functions().size()) {
    return std::nullopt;
  }
  const BoundScalarFunction& fn = bound.functions()[call->function.value()];
  if (!fn.deterministic || !fn.is_builtin) {
    return std::nullopt;
  }
  const bool is_like = CatalogNamesEqual(fn.name, "like");
  const bool is_glob = CatalogNamesEqual(fn.name, "glob");
  if (!is_like && !is_glob) {
    return std::nullopt;
  }
  const BoundExpressionId pat_id = TransparentPredicateId(bound, call->arguments[0]);
  if (!IsValidExpressionId(bound, pat_id)) {
    return std::nullopt;
  }
  const auto* lit = std::get_if<BoundLiteralExpression>(&bound.expression(pat_id).payload);
  if (lit == nullptr || lit->value.type() != SqlValueType::Text) {
    return std::nullopt;
  }
  const auto text_opt = lit->value.text_value();
  if (!text_opt.has_value()) {
    return std::nullopt;
  }
  const std::string_view pattern = text_opt->bytes();
  // Built-in LIKE/GLOB truncate patterns at embedded NUL bytes; avoid range scans on NUL patterns.
  if (pattern.empty() || pattern.find('\0') != std::string_view::npos) {
    return std::nullopt;
  }
  const auto col = LoopColumnOf(bound, core, call->arguments[1]);
  if (!col.has_value() || !col->column.has_value() ||
      !LoopOperandIdentity(bound, call->arguments[1]).has_value()) {
    return std::nullopt;
  }
  std::size_t prefix_len = 0U;
  while (prefix_len < pattern.size()) {
    const char ch = pattern[prefix_len];
    if (is_glob ? (ch == '*' || ch == '?' || ch == '[') : (ch == '%' || ch == '_')) {
      break;
    }
    ++prefix_len;
  }
  if (prefix_len == 0U) {
    return std::nullopt;
  }
  const std::string_view prefix = pattern.substr(0U, prefix_len);
  std::string lower;
  lower.reserve(prefix.size());
  if (is_like) {
    for (const char ch : prefix) {
      const auto byte = static_cast<unsigned char>(ch);
      if (byte >= 0x7FU) {
        return std::nullopt;
      }
      if (ch >= 'A' && ch <= 'Z') {
        lower.push_back(static_cast<char>(ch - 'A' + 'a'));
      } else {
        lower.push_back(ch);
      }
    }
    if (lower.back() == '@') {
      return std::nullopt;
    }
  } else {
    if (static_cast<unsigned char>(prefix.back()) >= 0x7FU) {
      return std::nullopt;
    }
    lower.assign(prefix.begin(), prefix.end());
  }
  std::string upper = lower;
  upper.back() = static_cast<char>(static_cast<unsigned char>(upper.back()) + 1U);
  return LikePrefixConstraint{
      .column = *col,
      .lower_prefix = std::move(lower),
      .upper_prefix = std::move(upper),
      .nocase = is_like,
  };
}

[[nodiscard]] OptimizerExpected<std::optional<InListConstraint>> ExtractInListConstraint(
    OptimizerErrorSlot& error_slot, const BoundQueryView& bound, const BoundSelectCore& core,
    BoundExpressionId transparent) {
  const auto& payload = bound.expression(transparent).payload;
  if (const auto* in = std::get_if<BoundInExpression>(&payload); in != nullptr && !in->negated) {
    const auto col = LoopColumnOf(bound, core, in->operand);
    if (!col.has_value() || !LoopOperandIdentity(bound, in->operand).has_value()) {
      return std::optional<InListConstraint>{};
    }
    return BuildInListConstraintFromBoundIn(&error_slot, bound, core, *col, *in);
  }

  if (const auto* bin = std::get_if<BoundBinaryExpression>(&payload);
      bin != nullptr && bin->operation == BoundBinaryOperation::LogicalOr) {
    constexpr std::size_t kMaxOrDisjuncts = 64U;
    std::vector<BoundExpressionId> stack{bin->right, bin->left};
    std::vector<BoundExpressionId> disjuncts;
    while (!stack.empty()) {
      const BoundExpressionId cur = TransparentPredicateId(bound, stack.back());
      stack.pop_back();
      if (!IsValidExpressionId(bound, cur)) {
        return std::optional<InListConstraint>{};
      }
      if (const auto* sub_or = std::get_if<BoundBinaryExpression>(&bound.expression(cur).payload);
          sub_or != nullptr && sub_or->operation == BoundBinaryOperation::LogicalOr) {
        if (disjuncts.size() + stack.size() + 2U > kMaxOrDisjuncts) {
          return std::optional<InListConstraint>{};
        }
        stack.push_back(sub_or->right);
        stack.push_back(sub_or->left);
      } else {
        disjuncts.push_back(cur);
        if (disjuncts.size() > kMaxOrDisjuncts) {
          return std::optional<InListConstraint>{};
        }
      }
    }
    if (disjuncts.size() < 2U) {
      return std::optional<InListConstraint>{};
    }

    std::optional<LoopColumnReference> target_col;
    TypeAffinity common_affinity = TypeAffinity::None;
    BoundCollationId common_collation{0};
    std::vector<BoundExpressionId> values;
    values.reserve(disjuncts.size());
    SourceMask rhs_mask = 0;

    for (const BoundExpressionId disj_id : disjuncts) {
      const auto* cmp = std::get_if<BoundComparisonExpression>(&bound.expression(disj_id).payload);
      if (cmp == nullptr || cmp->comparison != SqlComparison::Equal) {
        return std::optional<InListConstraint>{};
      }
      const auto lcol = LoopColumnOf(bound, core, cmp->left);
      const auto rcol = LoopColumnOf(bound, core, cmp->right);
      const bool l_is_col = lcol.has_value() && LoopOperandIdentity(bound, cmp->left).has_value();
      const bool r_is_col = rcol.has_value() && LoopOperandIdentity(bound, cmp->right).has_value();

      std::optional<LoopColumnReference> chosen_col;
      BoundExpressionId rhs{0};
      if (l_is_col && (!target_col.has_value() || *lcol == *target_col) &&
          IsSafeOrToInOperand(bound, cmp->right)) {
        chosen_col = *lcol;
        rhs = cmp->right;
      } else if (r_is_col && (!target_col.has_value() || *rcol == *target_col) &&
                 IsSafeOrToInOperand(bound, cmp->left)) {
        chosen_col = *rcol;
        rhs = cmp->left;
      } else {
        return std::optional<InListConstraint>{};
      }
      if (!target_col.has_value()) {
        target_col = *chosen_col;
        common_affinity = cmp->affinity;
        common_collation = cmp->collation;
      } else if (*chosen_col != *target_col || cmp->affinity != common_affinity ||
                 cmp->collation != common_collation) {
        return std::optional<InListConstraint>{};
      }
      auto mask = ExpressionSourceMask(bound, core.table_sources, rhs);
      if (!mask.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "expression has invalid source dependencies"));
      }
      if ((*mask & SourceBit(target_col->source_position)) != 0U) {
        return std::optional<InListConstraint>{};
      }
      rhs_mask |= *mask;
      values.push_back(rhs);
    }
    if (!target_col.has_value()) {
      return std::optional<InListConstraint>{};
    }
    return InListConstraint{
        .column = *target_col,
        .values = std::move(values),
        .subquery = std::nullopt,
        .affinity = common_affinity,
        .collation = common_collation,
        .rhs_prerequisites = rhs_mask,
        .from_or = true,
    };
  }
  return std::optional<InListConstraint>{};
}

[[nodiscard]] std::uint64_t EstimateSubqueryRowsDepth(const BoundSelect& owner,
                                                      BoundQueryId subquery_id,
                                                      std::size_t depth) noexcept {
  constexpr std::size_t kMaxSubqueryDepth = 8U;
  if (depth >= kMaxSubqueryDepth || subquery_id.value() >= owner.query_count()) {
    return kDefaultEstimatedRows;
  }
  const BoundQuery& q = owner.query(subquery_id);
  std::uint64_t total = 0U;
  if (q.recursive != nullptr) {
    total = kDefaultEstimatedRows;
    if (q.recursive->limit.has_value()) {
      if (const auto lim =
              BoundExpressionIntegerLiteralValue(owner.expressions(), q.recursive->limit->limit);
          lim.has_value() && *lim >= 0) {
        total = std::min(total, static_cast<std::uint64_t>(*lim));
      }
    }
    return std::max<std::uint64_t>(total, 1U);
  }
  if (q.window != nullptr) {
    total = EstimateSubqueryRowsDepth(owner, q.window->input_query, depth + 1U);
    if (q.limit.has_value()) {
      if (const auto lim = BoundExpressionIntegerLiteralValue(owner.expressions(), q.limit->limit);
          lim.has_value() && *lim >= 0) {
        total = std::min(total, static_cast<std::uint64_t>(*lim));
      }
    }
    return std::max<std::uint64_t>(total, 1U);
  }
  const auto all_cores = owner.query_cores();
  const auto cores = all_cores.subspan(q.core_begin, q.core_count);
  for (const BoundQueryCore& core : cores) {
    std::uint64_t arm_rows = kDefaultEstimatedRows;
    if (const auto* values = std::get_if<BoundValuesCore>(&core); values != nullptr) {
      arm_rows = static_cast<std::uint64_t>(values->rows.size());
    } else if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
      if (select->table_sources.empty() ||
          (select->aggregate.has_value() && select->aggregate->group_by.empty())) {
        arm_rows = 1U;
      } else {
        std::uint64_t prod = 1U;
        for (const BoundTableSource& src : select->table_sources) {
          std::uint64_t src_rows = kDefaultEstimatedRows;
          if (src.kind == BoundSourceKind::CatalogTable && src.table.has_value()) {
            src_rows = owner.catalog()
                           ->table(*src.table)
                           .statistics.estimated_rows.value_or(kDefaultEstimatedRows);
          } else if (src.kind == BoundSourceKind::Subquery && src.subquery.has_value()) {
            src_rows = EstimateSubqueryRowsDepth(owner, *src.subquery, depth + 1U);
          } else if (src.kind == BoundSourceKind::RecursiveWorkingTable) {
            src_rows = 1U;
          }
          prod = std::min(SaturatingMultiply(prod, std::max<std::uint64_t>(src_rows, 1U)),
                          kDefaultEstimatedRows);
        }
        arm_rows = prod;
        if (select->where.has_value()) {
          arm_rows = std::max<std::uint64_t>(1U, arm_rows / 4U);
        }
        if (select->aggregate.has_value() && !select->aggregate->group_by.empty()) {
          arm_rows = std::max<std::uint64_t>(1U, arm_rows / 8U);
        }
        if (select->quantifier == SelectQuantifier::Distinct) {
          arm_rows = std::max<std::uint64_t>(1U, arm_rows / 2U);
        }
      }
    }
    total = std::min(SaturatingAdd(total, arm_rows), kDefaultEstimatedRows);
  }
  if (q.limit.has_value()) {
    if (const auto lim = BoundExpressionIntegerLiteralValue(owner.expressions(), q.limit->limit);
        lim.has_value() && *lim >= 0) {
      total = std::min(total, static_cast<std::uint64_t>(*lim));
    }
  }
  return std::max<std::uint64_t>(total, 1U);
}

}  // namespace

OptimizerExpected<std::optional<InListConstraint>> BuildInListConstraintFromBoundIn(
    OptimizerErrorSlot* error_slot, const BoundQueryView& bound, const BoundSelectCore& core,
    LoopColumnReference column, const BoundInExpression& in) {
  const SourceMask self_bit = SourceBit(column.source_position);
  if (in.query.has_value()) {
    const BoundQueryId sq_id = *in.query;
    if (sq_id.value() == 0U || sq_id.value() >= bound.owner().query_count()) {
      return std::optional<InListConstraint>{};
    }
    const BoundQuery& sq = bound.owner().query(sq_id);
    if (sq.destination != BoundQueryDestination::Membership || sq.output_columns.size() != 1U ||
        sq.recursive != nullptr || sq.window != nullptr) {
      return std::optional<InListConstraint>{};
    }
    SourceMask rhs_mask = 0;
    for (const BoundQueryCapture& capture : sq.captures) {
      const auto* src_cap = std::get_if<BoundSourceCapture>(&capture);
      if (src_cap == nullptr) {
        return std::optional<InListConstraint>{};
      }
      if (const auto pos = SourcePosition(core.table_sources, src_cap->identity.source);
          pos.has_value()) {
        const SourceMask bit = SourceBit(*pos);
        if (bit == self_bit) {
          return std::optional<InListConstraint>{};
        }
        rhs_mask |= bit;
      }
    }
    return InListConstraint{
        .column = column,
        .values = {},
        .subquery = sq_id,
        .affinity = in.affinity,
        .collation = in.collation,
        .rhs_prerequisites = rhs_mask,
        .from_or = false,
    };
  }
  constexpr std::size_t kMaxInListKeys = 1024U;
  if (in.values.empty() || in.values.size() > kMaxInListKeys) {
    return std::optional<InListConstraint>{};
  }
  SourceMask rhs_mask = 0;
  for (const BoundExpressionId val_id : in.values) {
    if (!ExpressionIsDeterministic(bound, val_id) ||
        BoundExpressionContainsQuery(bound.expressions(), val_id)) {
      return std::optional<InListConstraint>{};
    }
    auto mask = ExpressionSourceMask(bound, core.table_sources, val_id);
    if (!mask.has_value()) {
      if (error_slot != nullptr) {
        return std::unexpected(
            RecordInvariantFailure(*error_slot, "expression has invalid source dependencies"));
      }
      return std::optional<InListConstraint>{};
    }
    if ((*mask & self_bit) != 0U) {
      return std::optional<InListConstraint>{};
    }
    rhs_mask |= *mask;
  }
  return InListConstraint{
      .column = column,
      .values = in.values,
      .subquery = std::nullopt,
      .affinity = in.affinity,
      .collation = in.collation,
      .rhs_prerequisites = rhs_mask,
      .from_or = false,
  };
}

std::uint64_t EstimateSubqueryRows(const BoundQueryView& bound_select,
                                   BoundQueryId subquery_id) noexcept {
  return EstimateSubqueryRowsDepth(bound_select.owner(), subquery_id, 0U);
}

LogEst EstimateInKeyCountLogEst(const BoundQueryView& bound_select,
                                const PhysicalInKeySource& in_source) noexcept {
  if (in_source.subquery.has_value()) {
    return ToLogEst(EstimateSubqueryRows(bound_select, *in_source.subquery));
  }
  return ToLogEst(std::max<std::size_t>(in_source.values.size(), 1U));
}

SqlTruthValue LogicalNot(SqlTruthValue value) noexcept {
  switch (value) {
    case SqlTruthValue::False:
      return SqlTruthValue::True;
    case SqlTruthValue::True:
      return SqlTruthValue::False;
    case SqlTruthValue::Null:
      return SqlTruthValue::Null;
  }
  return SqlTruthValue::Null;
}

SqlTruthValue LogicalAnd(SqlTruthValue left, SqlTruthValue right) noexcept {
  if (left == SqlTruthValue::False || right == SqlTruthValue::False) {
    return SqlTruthValue::False;
  }
  if (left == SqlTruthValue::True && right == SqlTruthValue::True) {
    return SqlTruthValue::True;
  }
  return SqlTruthValue::Null;
}

SqlTruthValue LogicalOr(SqlTruthValue left, SqlTruthValue right) noexcept {
  if (left == SqlTruthValue::True || right == SqlTruthValue::True) {
    return SqlTruthValue::True;
  }
  if (left == SqlTruthValue::False && right == SqlTruthValue::False) {
    return SqlTruthValue::False;
  }
  return SqlTruthValue::Null;
}

LogEst PredicateTruthProbability(const BoundQueryView& bound, BoundExpressionId id) noexcept {
  constexpr auto kProbabilityScale = std::uint64_t{1} << 27U;
  constexpr LogEst kProbabilityLogScale = 270;
  while (IsValidExpressionId(bound, id)) {
    const auto& payload = bound.expression(id).payload;
    if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&payload);
        likelihood != nullptr && likelihood->probability.has_value()) {
      return ToLogEst(static_cast<std::uint64_t>(*likelihood->probability *
                                                 static_cast<double>(kProbabilityScale))) -
             kProbabilityLogScale;
    }
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      id = alias->target;
    } else if (const auto* collate = std::get_if<BoundCollateExpression>(&payload);
               collate != nullptr) {
      id = collate->operand;
    } else {
      break;
    }
  }
  return 1;
}

bool SourceIsLeftOfRightJoin(std::span<const SourceJoinKind> joins, std::size_t position) noexcept {
  return std::ranges::any_of(joins.subspan(position + 1U), SourceJoinPreservesRight);
}

OptimizerExpected<void> ReduceNativeJoins(OptimizerErrorSlot& error_slot,
                                          const BoundQueryView& bound, const BoundSelectCore& core,
                                          std::span<SourceJoinKind> joins) {
  for (std::size_t position = 0; position < joins.size(); ++position) {
    joins[position] = core.table_sources[position].join;
  }
  for (std::size_t position = 0; position < joins.size(); ++position) {
    const bool left = SourceJoinPreservesLeft(joins[position]);
    const bool right = SourceIsLeftOfRightJoin(joins, position);
    if (!left && !right) {
      continue;
    }
    auto proved =
        NativeNonNullRowProof{error_slot, bound, core, joins, core.table_sources[position].id,
                              right}
            .Run();
    if (!proved.has_value()) {
      return std::unexpected(proved.error());
    }
    if (!*proved) {
      continue;
    }
    if (left) {
      joins[position] =
          SourceJoinPreservesRight(joins[position]) ? SourceJoinKind::Right : SourceJoinKind::Inner;
    }
    if (right) {
      for (std::size_t later = position + 1U; later < joins.size(); ++later) {
        if (SourceJoinPreservesRight(joins[later])) {
          joins[later] =
              SourceJoinPreservesLeft(joins[later]) ? SourceJoinKind::Left : SourceJoinKind::Inner;
        }
      }
    }
  }
  return {};
}

bool ConstraintCompatibleWithSource(const BoundSelectCore& core, std::size_t position,
                                    std::span<const SourceJoinKind> joins,
                                    const ReadPredicateTerm& term) noexcept {
  const auto& source = core.table_sources[position];
  const bool outer =
      SourceJoinPreservesLeft(joins[position]) || SourceJoinPreservesRight(joins[position]);
  if (!outer && !SourceIsLeftOfRightJoin(joins, position)) {
    return true;
  }
  return term.constraint_owner == source.id && (!outer || term.outer_on);
}

OptimizerExpected<void> PrepareLoopTerms(OptimizerErrorSlot& error_slot,
                                         const BoundQueryView& bound, const BoundSelectCore& core,
                                         std::span<const SourceJoinKind> joins,
                                         std::span<ReadPredicateTerm> terms) {
  for (ReadPredicateTerm& term : terms) {
    const auto transparent = TransparentPredicateId(bound, term.predicate);
    if (!IsValidExpressionId(bound, transparent)) {
      return std::unexpected(
          RecordInvariantFailure(error_slot, "loop term has an invalid expression"));
    }
    const auto analyze_operand = [&](BoundExpressionId operand, SourceMask& mask_out,
                                     std::optional<LoopColumnReference>& col_out,
                                     bool& is_col_out) -> OptimizerExpected<void> {
      const auto expressions = bound.expressions();
      if (operand.value() < expressions.size()) {
        const auto& payload = expressions[operand.value()].payload;
        if (std::holds_alternative<BoundLiteralExpression>(payload) ||
            std::holds_alternative<BoundLiteralTokenExpression>(payload) ||
            std::holds_alternative<BoundParameterExpression>(payload) ||
            std::holds_alternative<BoundCurrentTimeExpression>(payload)) {
          mask_out = 0U;
          col_out = std::nullopt;
          is_col_out = false;
          return {};
        }
        const auto* col_expr = std::get_if<BoundColumnExpression>(&payload);
        if (col_expr == nullptr || col_expr->column.value() < bound.source_columns().size()) {
          if (const auto identity =
                  BoundSourceLeafIdentityOf(expressions[operand.value()], bound.source_columns());
              identity.has_value()) {
            is_col_out = true;
            if (IsCapturedSource(bound, identity->source)) {
              mask_out = 0U;
              col_out = std::nullopt;
              return {};
            }
            const auto source_pos = SourcePosition(core.table_sources, identity->source);
            if (!source_pos.has_value()) {
              return std::unexpected(
                  RecordInvariantFailure(error_slot, "expression has invalid source dependencies"));
            }
            mask_out = SourceBit(*source_pos);
            std::optional<ColumnId> column;
            if (identity->column.has_value()) {
              const auto& declaration = core.table_sources[*source_pos];
              const auto& bound_column = bound.source_columns()[identity->column->value()];
              column = (declaration.kind == BoundSourceKind::SchemaTable ||
                        declaration.kind == BoundSourceKind::Subquery ||
                        declaration.kind == BoundSourceKind::RecursiveWorkingTable ||
                        declaration.kind == BoundSourceKind::VirtualTable)
                           ? std::optional{ColumnId{identity->column->value() -
                                                    declaration.source_column_begin}}
                           : std::optional<ColumnId>{bound_column.catalog_column};
              if (!column.has_value()) {
                col_out = std::nullopt;
                return {};
              }
            }
            col_out = LoopColumnReference{
                .source_position = static_cast<std::uint32_t>(*source_pos),
                .column = column,
            };
            return {};
          }
        }
      }
      auto mask = ExpressionSourceMask(bound, core.table_sources, operand);
      if (!mask.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "expression has invalid source dependencies"));
      }
      mask_out = *mask;
      const auto identity = LoopOperandIdentity(bound, operand);
      is_col_out = identity.has_value();
      col_out = identity.has_value() ? LoopColumnOf(bound, core, operand) : std::nullopt;
      return {};
    };
    term.comparison =
        std::get_if<BoundComparisonExpression>(&bound.expression(transparent).payload);
    if (term.comparison != nullptr) {
      if (auto ok = analyze_operand(term.comparison->left, term.left_prerequisites,
                                    term.left_column, term.left_is_column);
          !ok.has_value()) {
        return ok;
      }
      if (auto ok = analyze_operand(term.comparison->right, term.right_prerequisites,
                                    term.right_column, term.right_is_column);
          !ok.has_value()) {
        return ok;
      }
      term.prerequisites = term.left_prerequisites | term.right_prerequisites;
    } else if (const auto* between =
                   std::get_if<BoundBetweenExpression>(&bound.expression(transparent).payload);
               between != nullptr && !between->negated) {
      SourceMask operand_mask = 0U;
      if (auto ok = analyze_operand(between->operand, operand_mask, term.left_column,
                                    term.left_is_column);
          !ok.has_value()) {
        return ok;
      }
      auto low = ExpressionSourceMask(bound, core.table_sources, between->low);
      auto high = ExpressionSourceMask(bound, core.table_sources, between->high);
      if (!low.has_value() || !high.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "expression has invalid source dependencies"));
      }
      term.between = between;
      term.left_prerequisites = *low;
      term.right_prerequisites = *high;
      term.prerequisites = operand_mask | *low | *high;
    } else {
      auto prerequisites = ExpressionSourceMask(bound, core.table_sources, term.predicate);
      if (!prerequisites.has_value()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "expression has invalid source dependencies"));
      }
      term.prerequisites = *prerequisites;
      term.like_prefix = ExtractLikePrefixConstraint(bound, core, transparent);
      if (!term.like_prefix.has_value()) {
        auto in_list = ExtractInListConstraint(error_slot, bound, core, transparent);
        if (!in_list.has_value()) {
          return std::unexpected(in_list.error());
        }
        term.in_list = std::move(*in_list);
      }
    }
    term.truth_probability = PredicateTruthProbability(bound, term.predicate);
    if (const auto origin = bound.expression(transparent).properties.on_origin;
        origin.has_value()) {
      const auto position = origin->source_ordinal();
      if (position == 0U || position >= core.table_sources.size()) {
        return std::unexpected(
            RecordInvariantFailure(error_slot, "ON term has an invalid native source owner"));
      }
      const auto native_owner = core.table_sources[position].id;
      const auto declared = core.table_sources[position].join;
      const auto join = joins[position];
      term.outer_on =
          origin->IsOuter(SourceJoinPreservesLeft(declared) || SourceJoinPreservesRight(declared),
                          SourceJoinPreservesLeft(join) || SourceJoinPreservesRight(join));
      const SourceMask owner = SourceBit(position);
      if (term.outer_on) {
        term.constraint_owner = native_owner;
        term.prerequisites |= owner;
        term.key_floor = owner - 1U;
      } else if ((term.prerequisites >> 1U) < owner) {
        term.constraint_owner = native_owner;
      }
    }
    term.equivalence = (term.comparison != nullptr && term.left_is_column && term.right_is_column)
                           ? TermIsEquivalence(bound, core, joins, term)
                           : false;
  }
  return {};
}

ReadPredicateTermList CollectLoopTerms(const BoundQueryView& bound, const BoundSelectCore& core) {
  std::size_t total_terms = core.where.has_value() ? CountConjuncts(bound, *core.where) : 0U;
  for (const BoundTableSource& source : core.table_sources) {
    if (source.on.has_value()) {
      total_terms += CountConjuncts(bound, *source.on);
    }
  }
  ReadPredicateTermList terms;
  terms.reserve(total_terms);
  const auto append = [&](BoundExpressionId expression, std::optional<BoundSourceId> owner) {
    std::size_t position = 0;
    auto visitor = [&](BoundExpressionId predicate) {
      terms.push_back(ReadPredicateTerm{
          .predicate = predicate,
          .conjunct_position = static_cast<std::uint32_t>(position++),
          .on_source = owner,
          .origin =
              owner.has_value() ? PhysicalPredicateOrigin::On : PhysicalPredicateOrigin::Where,
      });
      return true;
    };
    static_cast<void>(VisitConjuncts(bound, expression, &visitor));
  };
  if (core.where.has_value()) {
    append(*core.where, std::nullopt);
  }
  for (const BoundTableSource& source : core.table_sources) {
    if (source.on.has_value()) {
      append(*source.on, source.id);
    }
  }
  return terms;
}

bool CanFilterAutomaticIndex(const BoundQueryView& bound, const BoundSelectCore& core,
                             std::span<const SourceJoinKind> joins, std::size_t position,
                             const ReadPredicateTerm& term) {
  const auto& source = core.table_sources[position];
  if (SourceIsLeftOfRightJoin(joins, position) ||
      (SourceJoinPreservesLeft(joins[position])
           ? !term.outer_on || term.constraint_owner != source.id
           : term.outer_on) ||
      !ExpressionIsDeterministic(bound, term.predicate)) {
    return false;
  }
  bool single_table = true;
  auto visitor = [&](BoundSourceId dependency) { single_table &= dependency == source.id; };
  return VisitExpressionSources(bound, term.predicate, visitor) && single_table;
}

SourceInfo ResolveTableSource(const BoundQueryView& bound_select, const BoundTableSource& source) {
  if (source.kind == BoundSourceKind::SchemaTable) {
    return SourceInfo{
        .estimated_rows = kDefaultEstimatedRows,
        .estimated_row_size = 1,
        .table = std::nullopt,
        .id = source.id,
        .root_page = RootPageId{1},
        .source_kind = BoundSourceKind::SchemaTable,
        .single_row = false,
        .rowid_eligible = true,
    };
  }
  if (source.kind == BoundSourceKind::VirtualTable) {
    return SourceInfo{
        .estimated_rows = kDefaultEstimatedRows,
        .estimated_row_size = 1,
        .table = std::nullopt,
        .subquery = std::nullopt,
        .id = source.id,
        .root_page = RootPageId{},
        .source_kind = BoundSourceKind::VirtualTable,
        .single_row = false,
        .rowid_eligible = false,
    };
  }
  if (source.kind == BoundSourceKind::Subquery ||
      source.kind == BoundSourceKind::RecursiveWorkingTable) {
    const std::uint64_t estimated =
        source.kind == BoundSourceKind::RecursiveWorkingTable
            ? 1U
            : (source.subquery.has_value() ? EstimateSubqueryRows(bound_select, *source.subquery)
                                           : kDefaultEstimatedRows);
    return SourceInfo{
        .estimated_rows = estimated,
        .estimated_row_size = 1,
        .table = std::nullopt,
        .subquery = source.subquery,
        .id = source.id,
        .root_page = RootPageId{},
        .source_kind = source.kind,
        .single_row = false,
        .rowid_eligible = false,
    };
  }

  const TableId table_id = source.table.value_or(TableId{});
  const CatalogTable& table = bound_select.catalog()->table(table_id);
  std::uint64_t estimated_rows = table.statistics.estimated_rows.value_or(kDefaultEstimatedRows);
  if (estimated_rows < kMinimumDefaultIndexRows &&
      std::ranges::any_of(
          bound_select.catalog()->table_indexes(table_id),
          [&](IndexId index) {
            return !bound_select.catalog()->index(index).statistics.has_stat1;
          })) {
    estimated_rows = kMinimumDefaultIndexRows;
  }
  const std::uint64_t row_size = table.statistics.average_row_size.value_or(
      table.derived_row_size != 0U ? table.derived_row_size : DerivedTableRowSize(table));
  return SourceInfo{
      .estimated_rows = estimated_rows,
      .estimated_row_size = row_size,
      .table = table_id,
      .id = source.id,
      .root_page = table.root_page,
      .estimated_row_size_log_est = std::max<LogEst>(ToLogEst(row_size), 1),
      .source_kind = BoundSourceKind::CatalogTable,
      .single_row = false,
      .rowid_eligible = !table.without_rowid,
  };
}

SourceInfo ResolveCoreSource(const BoundQueryView& bound_select, std::size_t core_index) {
  const auto& core = std::get<BoundSelectCore>(bound_select.query_cores()[core_index]);
  if (core.table_sources.empty()) {
    return SourceInfo{
        .estimated_rows = 1,
        .estimated_row_size = 1,
        .table = std::nullopt,
        .root_page = RootPageId{},
        .source_kind = BoundSourceKind::CatalogTable,
        .single_row = true,
        .rowid_eligible = false,
    };
  }
  return ResolveTableSource(bound_select, core.table_sources.front());
}

bool IsAdvancedLogicalPlan(const LogicalQueryView& logical_plan) {
  return std::ranges::any_of(logical_plan.nodes(), [](const LogicalNode& node) {
    return std::holds_alternative<LogicalValuesNode>(node.payload) ||
           std::holds_alternative<LogicalDistinctNode>(node.payload) ||
           std::holds_alternative<LogicalCompoundNode>(node.payload) ||
           std::holds_alternative<LogicalAdvancedOrderNode>(node.payload) ||
           std::holds_alternative<LogicalAggregateNode>(node.payload) ||
           std::holds_alternative<LogicalHavingNode>(node.payload) ||
           std::holds_alternative<LogicalJoinNode>(node.payload);
  });
}

bool UsesUnionLimitOne(const BoundQueryView& bound_select, std::size_t compound_index) {
  const std::span<const CompoundOperator> operations = bound_select.compound_operators();
  if (!bound_select.order_by().empty() || !IsUnionLimitOne(bound_select) ||
      compound_index >= operations.size() ||
      operations[compound_index] != CompoundOperator::Union) {
    return false;
  }
  return std::ranges::none_of(operations.subspan(compound_index + 1U), IsSetBarrier);
}

std::optional<std::size_t> OrderedUnionLimitOneCoreStart(const BoundQueryView& bound_select,
                                                         bool set_then_order) {
  if (set_then_order || bound_select.order_by().empty() || !IsUnionLimitOne(bound_select)) {
    return std::nullopt;
  }

  const std::span<const CompoundOperator> operations = bound_select.compound_operators();
  std::size_t operation_start = 0;
  std::size_t core_start = 0;
  for (std::size_t index = 0; index < operations.size(); ++index) {
    if (IsSetBarrier(operations[index])) {
      operation_start = index + 1U;
      core_start = index + 2U;
    }
  }
  if (std::ranges::none_of(operations.subspan(operation_start), [](CompoundOperator operation) {
        return operation == CompoundOperator::Union;
      })) {
    return std::nullopt;
  }
  return core_start;
}

bool UsesOrderedUnionAllRuntimeLimit(const BoundQueryView& bound_select, bool set_then_order) {
  const std::span<const CompoundOperator> operations = bound_select.compound_operators();
  return !set_then_order && !bound_select.order_by().empty() && bound_select.limit() != nullptr &&
         !operations.empty() && std::ranges::all_of(operations, [](CompoundOperator operation) {
           return operation == CompoundOperator::UnionAll;
         });
}

const LogicalOrderNode* LogicalOrderOf(const LogicalQueryView& logical_plan) noexcept {
  if (logical_plan.bound_select().order_by().empty()) {
    return nullptr;
  }
  const auto* output =
      std::get_if<LogicalOutputNode>(&logical_plan.node(logical_plan.root()).payload);
  if (output == nullptr || output->input.value() >= logical_plan.nodes().size()) {
    return nullptr;
  }
  LogicalNodeId input = output->input;
  if (logical_plan.bound_select().limit() != nullptr) {
    const auto* limit = std::get_if<LogicalLimitNode>(&logical_plan.node(input).payload);
    if (limit == nullptr || limit->input.value() >= logical_plan.nodes().size()) {
      return nullptr;
    }
    input = limit->input;
  }
  return std::get_if<LogicalOrderNode>(&logical_plan.node(input).payload);
}

ReadPredicateAnalysis AnalyzeReadPredicate(const BoundQueryView& bound_select,
                                           const SourceInfo& source,
                                           std::optional<BoundExpressionId> where) {
  ReadPredicateAnalysis analysis;
  if (!where.has_value()) {
    return analysis;
  }

  std::size_t index = 0U;
  auto visit = [&](BoundExpressionId term) -> bool {
    const std::size_t pos = index++;
    const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, term);
    if (truth.has_value() && *truth == SqlTruthValue::True) {
      return true;
    }
    if (source.single_row || IsStatementGuard(bound_select, term)) {
      analysis.guards.push_back(term);
    } else {
      analysis.terms.push_back(ReadPredicateTerm{
          .predicate = term,
          .conjunct_position = static_cast<std::uint32_t>(pos),
      });
    }
    return true;
  };
  static_cast<void>(VisitConjuncts(bound_select, *where, &visit));
  return analysis;
}

SqlComparison ReverseComparison(SqlComparison comparison) noexcept {
  switch (comparison) {
    case SqlComparison::Less:
      return SqlComparison::Greater;
    case SqlComparison::LessEqual:
      return SqlComparison::GreaterEqual;
    case SqlComparison::Greater:
      return SqlComparison::Less;
    case SqlComparison::GreaterEqual:
      return SqlComparison::LessEqual;
    case SqlComparison::Equal:
    case SqlComparison::NotEqual:
    case SqlComparison::Is:
    case SqlComparison::IsNot:
      return comparison;
  }
  return comparison;
}

bool IsNullLiteral(const BoundQueryView& bound_select, BoundExpressionId id) noexcept {
  id = TransparentPredicateId(bound_select, id);
  if (!IsValidExpressionId(bound_select, id)) {
    return false;
  }
  const auto* literal = std::get_if<BoundLiteralExpression>(&bound_select.expression(id).payload);
  return literal != nullptr && literal->value.type() == SqlValueType::Null;
}

std::optional<LoopColumnReference> LoopColumnOf(const BoundQueryView& bound,
                                                const BoundSelectCore& core,
                                                BoundExpressionId expression) {
  const auto identity = LoopOperandIdentity(bound, expression);
  if (!identity.has_value()) {
    return std::nullopt;
  }
  const auto source = SourcePosition(core.table_sources, identity->source);
  if (!source.has_value()) {
    return std::nullopt;
  }
  std::optional<ColumnId> column;
  if (identity->column.has_value()) {
    const auto& declaration = core.table_sources[*source];
    const auto& bound_column = bound.source_columns()[identity->column->value()];
    column =
        (declaration.kind == BoundSourceKind::SchemaTable ||
         declaration.kind == BoundSourceKind::Subquery ||
         declaration.kind == BoundSourceKind::RecursiveWorkingTable ||
         declaration.kind == BoundSourceKind::VirtualTable)
            ? std::optional{ColumnId{identity->column->value() - declaration.source_column_begin}}
            : std::optional<ColumnId>{bound_column.catalog_column};
    if (!column.has_value()) {
      return std::nullopt;
    }
  }
  return LoopColumnReference{
      .source_position = static_cast<std::uint32_t>(*source),
      .column = column,
  };
}

}  // namespace modern_sqlite::optimizer_detail
