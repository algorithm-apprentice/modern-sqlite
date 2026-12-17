#include "physical_plan_internal.hpp"

namespace modern_sqlite::optimizer_detail {

namespace {

class NativeNonNullRowProof final {
 public:
  NativeNonNullRowProof(const BoundQueryView& bound, const BoundSelectCore& core,
                        std::span<const SourceJoinKind> joins, BoundSourceId source, bool right)
      : bound_(bound), core_(core), joins_(joins), source_(source), right_(right) {}

  [[nodiscard]] std::expected<bool, OptimizerError> Run() {
    // Native append is left-associated; later roots enter walker state.
    bool first = true;
    const auto test = [&](BoundExpressionId id) {
      const bool proved = Evaluate(id, first ? State::Root : State::Walker);
      first = false;
      return proved;
    };
    bool proved = core_.pre_having_where.has_value() && test(*core_.pre_having_where);
    for (const auto& source : core_.table_sources) {
      if (proved || error_.has_value()) {
        break;
      }
      if (source.on.has_value()) {
        proved = test(*source.on);
      }
    }
    if (error_.has_value()) {
      return std::unexpected(std::move(*error_));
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
      error_ = InvariantFailure("native null-row proof has an invalid expression");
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
            error_ = InvariantFailure("native null-row proof has an invalid ON owner");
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
          error_ = InvariantFailure("native null-row proof has an invalid source leaf");
          return false;
        } else {
          error_ = InvariantFailure("native null-row proof has an unmapped expression");
          return false;
        }
      }
      if (!result.has_value()) {
        error_ = InvariantFailure("native null-row proof has no continuation result");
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

  const BoundQueryView& bound_;
  const BoundSelectCore& core_;
  std::span<const SourceJoinKind> joins_;
  BoundSourceId source_;
  bool right_;
  std::vector<Continuation> continuations_{};
  std::optional<OptimizerError> error_{};
};

[[nodiscard]] bool TermIsEquivalence(const BoundQueryView& bound, const BoundSelectCore& core,
                                     std::span<const SourceJoinKind> joins,
                                     const ReadPredicateTerm& term);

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

[[nodiscard]] std::uint64_t SaturatingAdd(std::uint64_t left, std::uint64_t right) noexcept {
  if (right > std::numeric_limits<std::uint64_t>::max() - left) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return left + right;
}

[[nodiscard]] std::uint64_t SaturatingMultiply(std::uint64_t left, std::uint64_t right) noexcept {
  if (left != 0U && right > std::numeric_limits<std::uint64_t>::max() / left) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return left * right;
}

[[nodiscard]] std::uint64_t AffinityWidthUnits(TypeAffinity affinity) noexcept {
  switch (affinity) {
    case TypeAffinity::None:
    case TypeAffinity::Text:
    case TypeAffinity::Blob:
      return 5;
    case TypeAffinity::Integer:
    case TypeAffinity::Real:
    case TypeAffinity::Numeric:
      return 1;
  }
  return 5;
}

[[nodiscard]] bool IsRegisteredCollation(const BoundQueryView& bound_select,
                                         std::string_view name) noexcept {
  if (bound_select.has_all_core_collations() &&
      (CatalogNamesEqual(name, "BINARY") || CatalogNamesEqual(name, "NOCASE") ||
       CatalogNamesEqual(name, "RTRIM"))) [[likely]] {
    return true;
  }
  return std::ranges::any_of(
      bound_select.registered_collations(),
      [name](const std::string& registered) { return CatalogNamesEqual(registered, name); });
}

[[nodiscard]] bool IsSubtypeProducingBuiltin(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  const char c0 = name.front();
  if (c0 == '-') {
    return name == "->";
  }
  if (c0 != 'j' && c0 != 'J') {
    return false;
  }
  return CatalogNamesEqual(name, "json") || CatalogNamesEqual(name, "json_array") ||
         CatalogNamesEqual(name, "json_object") || CatalogNamesEqual(name, "json_quote") ||
         CatalogNamesEqual(name, "json_extract") || CatalogNamesEqual(name, "json_insert") ||
         CatalogNamesEqual(name, "json_replace") || CatalogNamesEqual(name, "json_set") ||
         CatalogNamesEqual(name, "json_array_insert") || CatalogNamesEqual(name, "json_remove") ||
         CatalogNamesEqual(name, "json_patch");
}

[[nodiscard]] bool ExpressionMightProduceSubtype(const BoundQueryView& bound_select,
                                                 BoundExpressionId root) {
  std::array<std::uint32_t, 32> inline_stack{};
  std::vector<BoundExpressionId> overflow_stack;
  std::size_t inline_size = 0U;
  const auto push = [&](BoundExpressionId id) {
    if (overflow_stack.empty() && inline_size < inline_stack.size()) {
      inline_stack[inline_size++] = id.value();
    } else {
      overflow_stack.push_back(id);
    }
  };
  const auto empty = [&]() noexcept { return overflow_stack.empty() && inline_size == 0U; };
  const auto pop = [&]() noexcept {
    if (!overflow_stack.empty()) {
      const BoundExpressionId id = overflow_stack.back();
      overflow_stack.pop_back();
      return id;
    }
    return BoundExpressionId{inline_stack[--inline_size]};
  };
  push(root);
  std::size_t visited = 0U;
  constexpr std::size_t kMaxSubtypeWalk = 128U;
  while (!empty()) {
    if (++visited > kMaxSubtypeWalk) {
      return true;
    }
    const BoundExpressionId id = pop();
    if (!IsValidExpressionId(bound_select, id)) {
      continue;
    }
    const auto& payload = bound_select.expression(id).payload;
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      push(alias->target);
    } else if (const auto* collate = std::get_if<BoundCollateExpression>(&payload);
               collate != nullptr) {
      push(collate->operand);
    } else if (const auto* like = std::get_if<BoundLikelihoodExpression>(&payload);
               like != nullptr) {
      push(like->operand);
    } else if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
               unary != nullptr && unary->operation == BoundUnaryOperation::Positive) {
      push(unary->operand);
    } else if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
      push(cast->operand);
    } else if (const auto* aff = std::get_if<BoundAffinityExpression>(&payload); aff != nullptr) {
      push(aff->operand);
    } else if (const auto* coal = std::get_if<BoundCoalesceExpression>(&payload); coal != nullptr) {
      for (const BoundExpressionId arg : coal->arguments) {
        push(arg);
      }
    } else if (const auto* cond = std::get_if<BoundConditionalExpression>(&payload);
               cond != nullptr) {
      for (std::size_t i = 1U; i < cond->arguments.size(); i += 2U) {
        push(cond->arguments[i]);
      }
      if (cond->arguments.size() % 2U == 1U) {
        push(cond->arguments.back());
      }
    } else if (const auto* cs = std::get_if<BoundCaseExpression>(&payload); cs != nullptr) {
      for (const BoundCaseBranch& branch : cs->branches) {
        push(branch.then);
      }
      if (cs->else_expression.has_value()) {
        push(*cs->else_expression);
      }
    } else if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload);
               call != nullptr && call->function.value() < bound_select.functions().size()) {
      const BoundScalarFunction& fn = bound_select.functions()[call->function.value()];
      if (!fn.is_builtin || IsSubtypeProducingBuiltin(fn.name)) {
        return true;
      }
      if (CatalogNamesEqual(fn.name, "nullif")) {
        if (!call->arguments.empty()) {
          push(call->arguments.front());
        }
      } else if (CatalogNamesEqual(fn.name, "min") || CatalogNamesEqual(fn.name, "max")) {
        for (const BoundExpressionId arg : call->arguments) {
          push(arg);
        }
      }
    }
  }
  return false;
}

[[nodiscard]] bool ExpressionReferencesSource(const BoundQueryView& bound_select,
                                              BoundSourceId source_id, BoundExpressionId id) {
  bool depends = false;
  auto visitor = [&](BoundSourceId owner) {
    if (owner == source_id) {
      depends = true;
    }
  };
  if (!binder_detail::VisitSourceOwners(bound_select.expressions(), bound_select.source_columns(),
                                        id, CaptureLookup(bound_select), visitor)) {
    return false;
  }
  return depends;
}

void MarkRequiredSourceValues(
    const BoundQueryView& bound_select, BoundSourceId source_id, BoundExpressionId id,
    SmallBitset* columns, bool* rowid,
    std::optional<std::size_t> source_column_begin = std::nullopt,
    const CatalogIndex* covering_index = nullptr,
    std::vector<PhysicalCoveringIndexExpression>* covering_expressions = nullptr) {
  auto visitor = [&](const BoundSourceLeafIdentity& identity, std::optional<BoundExpressionId>) {
    if (identity.source != source_id) {
      return true;
    }
    if (!identity.column.has_value()) {
      *rowid = true;
    } else if (source_column_begin.has_value()) {
      if (identity.column->value() >= *source_column_begin) {
        const std::size_t local_col = identity.column->value() - *source_column_begin;
        if (local_col < columns->size()) {
          columns->Set(local_col);
        }
      }
    } else {
      const auto column = bound_select.source_columns()[identity.column->value()].catalog_column;
      if (column.has_value() && column->value < columns->size()) {
        columns->Set(column->value);
      }
    }
    return true;
  };
  if (covering_index == nullptr) {
    if (!binder_detail::VisitSourceLeaves(bound_select.expressions(), bound_select.source_columns(),
                                          id, CaptureLookup(bound_select),
                                          BoundSourceDependency::Value, visitor)) {
      std::terminate();
    }
    return;
  }
  auto capture_visitor = [&](const BoundQueryCapture& capture) {
    const auto* leaf = std::get_if<BoundSourceCapture>(&capture);
    return leaf == nullptr || visitor(leaf->identity, leaf->value);
  };
  const auto node_visitor =
      [&](BoundExpressionId node_id,
          const BoundExpression& expr) -> binder_detail::ExpressionWalkControl {
    const bool candidate_kind = std::visit(
        [](const auto& payload) {
          using P = std::decay_t<decltype(payload)>;
          return !std::is_same_v<P, BoundLiteralExpression> &&
                 !std::is_same_v<P, BoundLiteralTokenExpression> &&
                 !std::is_same_v<P, BoundParameterExpression> &&
                 !std::is_same_v<P, BoundCurrentTimeExpression> &&
                 !std::is_same_v<P, BoundColumnExpression> &&
                 !std::is_same_v<P, BoundRowIdExpression> &&
                 !std::is_same_v<P, BoundAliasReferenceExpression> &&
                 !std::is_same_v<P, BoundCollateExpression> &&
                 !std::is_same_v<P, BoundSubqueryExpression> &&
                 !std::is_same_v<P, BoundAggregateCallExpression> &&
                 !std::is_same_v<P, BoundWindowCallExpression>;
        },
        expr.payload);
    if (!candidate_kind || ExpressionMightProduceSubtype(bound_select, node_id) ||
        !ExpressionReferencesSource(bound_select, source_id, node_id)) {
      return binder_detail::ExpressionWalkControl::Continue;
    }
    for (std::size_t t = 0U; t < covering_index->key_term_count && t < covering_index->terms.size();
         ++t) {
      const auto* schema_expr = std::get_if<SchemaExpression>(&covering_index->terms[t].target);
      if (schema_expr == nullptr) {
        continue;
      }
      if (BoundExpressionMatchesIndexExpression(bound_select, source_id, covering_index->table,
                                                *schema_expr, node_id,
                                                /*strip_outer_collate=*/false)) {
        if (covering_expressions != nullptr) {
          covering_expressions->push_back(PhysicalCoveringIndexExpression{
              .expression = node_id,
              .field_index = static_cast<std::uint32_t>(t),
          });
        }
        return binder_detail::ExpressionWalkControl::Prune;
      }
    }
    return binder_detail::ExpressionWalkControl::Continue;
  };
  if (!binder_detail::VisitQueryDependencies(
          bound_select.expressions(), bound_select.source_columns(), id,
          CaptureLookup(bound_select), BoundSourceDependency::Value, capture_visitor,
          node_visitor)) {
    std::terminate();
  }
}

[[nodiscard]] LogEst EstimateEqualityPrefixLogEst(
    const BoundQueryView& bound_select, std::span<const PhysicalIndexEquality> equalities,
    std::uint64_t input_rows, std::span<const std::uint64_t> rows_per_prefix = {}) noexcept {
  LogEst estimate = ToLogEst(input_rows);
  LogEst previous_prefix = estimate;
  for (std::size_t equality = 0; equality < equalities.size(); ++equality) {
    const std::size_t prefix = equality + 1U;
    const LogEst next_prefix = prefix < rows_per_prefix.size() ? ToLogEst(rows_per_prefix[prefix])
                                                               : DefaultPrefixLogEst(prefix);
    estimate += next_prefix - previous_prefix;
    previous_prefix = next_prefix;
    if (!equalities[equality].reject_null &&
        IsNullLiteral(bound_select, equalities[equality].key)) {
      estimate += kLogEstScale;
    }
  }
  return estimate;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] LogEst EstimateRangeOutputLogEst(LogEst input, std::uint32_t bound_count) noexcept {
  const auto bounds = static_cast<LogEst>(bound_count);
  const LogEst reduction = (bounds + static_cast<LogEst>(bound_count == 2U)) * kRangeReduction;
  return std::min(input - bounds, std::max(input - reduction, kMinimumRangeOutput));
}

[[nodiscard]] LogEst EstimateIndexOutputLogEst(const BoundQueryView& bound_select,
                                               const CatalogIndex& index,
                                               const IndexCandidateNode& node,
                                               std::uint64_t index_rows) noexcept {
  const std::span<const std::uint64_t> prefixes =
      index.statistics.has_stat1 ? std::span<const std::uint64_t>{index.statistics.rows_per_prefix}
                                 : std::span<const std::uint64_t>{};
  LogEst estimate =
      EstimateEqualityPrefixLogEst(bound_select, node.equalities, index_rows, prefixes);
  if (node.equalities.size() == index.key_term_count && index.unique) {
    const bool only_ordinary_equalities = std::ranges::all_of(
        node.equalities,
        [](const PhysicalIndexEquality& equality) { return equality.reject_null; });
    if (only_ordinary_equalities || index.unique_not_null) {
      estimate = std::min<LogEst>(estimate, 0);
    }
  }

  if (node.range.has_value()) {
    const auto bounds = static_cast<std::uint32_t>(node.range->lower.has_value()) +
                        static_cast<std::uint32_t>(node.range->upper.has_value());
    estimate = EstimateRangeOutputLogEst(estimate, bounds);
  }
  return estimate;
}

[[nodiscard]] bool IsUniqueLookupShortcut(const BoundQueryView& bound_select,
                                          const IndexCandidateNode& node) noexcept {
  return bound_select.catalog()->index(node.index).key_term_count <= kShortcutIndexTermLimit &&
         IsOneRowIndexLookup(bound_select, node);
}

[[nodiscard]] bool CandidateUsesInSource(const ReadAccessCandidate& candidate) noexcept {
  if (const auto* index = std::get_if<IndexCandidatePlan>(&candidate.payload); index != nullptr) {
    return IndexHasInSource(index->node);
  }
  if (const auto* rowid = std::get_if<RowIdCandidatePlan>(&candidate.payload); rowid != nullptr) {
    return rowid->in_source.has_value();
  }
  return false;
}

void ComputeSubsetSummary(ReadAccessCandidate& candidate) noexcept {
  candidate.subset_has_in_source = CandidateUsesInSource(candidate);
  candidate.subset_term_mask = 0U;
  candidate.subset_term_count = 0U;
  candidate.subset_summary_overflow = false;
  VisitLoopTerms(candidate, [&](std::size_t term) noexcept {
    ++candidate.subset_term_count;
    if (term < 64U) {
      candidate.subset_term_mask |= (std::uint64_t{1} << term);
    } else {
      candidate.subset_summary_overflow = true;
    }
  });
  candidate.subset_summary_ready = true;
}

[[nodiscard]] bool LoopIsCheaperProperSubset(const ReadAccessCandidate& left,
                                             const ReadAccessCandidate& right) {
  const bool left_in =
      left.subset_summary_ready ? left.subset_has_in_source : CandidateUsesInSource(left);
  const bool right_in =
      right.subset_summary_ready ? right.subset_has_in_source : CandidateUsesInSource(right);
  if (left_in != right_in) {
    return false;
  }
  const auto& left_cost = left.published.cost;
  const auto& right_cost = right.published.cost;
  if (left_cost.run_log_est > right_cost.run_log_est &&
      left_cost.output_log_est > right_cost.output_log_est) {
    return false;
  }
  if (left.published.index == right.published.index &&
      left.published.equality_term_count < right.published.equality_term_count &&
      !(left.published.covering && !right.published.covering)) {
    return true;
  }
  if (left.published.covering && !right.published.covering) {
    return false;
  }
  if (left.subset_summary_ready && right.subset_summary_ready && !left.subset_summary_overflow &&
      !right.subset_summary_overflow) [[likely]] {
    return left.subset_term_count < right.subset_term_count &&
           (left.subset_term_mask & right.subset_term_mask) == left.subset_term_mask;
  }
  if (LoopTermCount(left) >= LoopTermCount(right)) {
    return false;
  }
  bool subset = true;
  VisitLoopTerms(left, [&](std::size_t term) { subset = subset && LoopUsesTerm(right, term); });
  return subset;
}

void AdjustLoopSubsetCost(std::span<const ReadAccessCandidate> loops,
                          ReadAccessCandidate& candidate) {
  if (candidate.published.kind != PhysicalAccessKind::IndexScan) {
    return;
  }
  ComputeSubsetSummary(candidate);
  for (const ReadAccessCandidate& loop : loops) {
    if (loop.source_position != candidate.source_position ||
        loop.published.kind != PhysicalAccessKind::IndexScan) {
      continue;
    }
    auto& cost = candidate.published.cost;
    if (LoopIsCheaperProperSubset(loop, candidate)) {
      cost.run_log_est = std::min(cost.run_log_est, loop.published.cost.run_log_est);
      cost.output_log_est = std::min(cost.output_log_est, loop.published.cost.output_log_est - 1);
    } else if (LoopIsCheaperProperSubset(candidate, loop)) {
      cost.run_log_est = std::max(cost.run_log_est, loop.published.cost.run_log_est);
      cost.output_log_est = std::max(cost.output_log_est, loop.published.cost.output_log_est + 1);
    }
  }
}

[[nodiscard]] std::optional<std::size_t> FindLesserLoop(std::span<const ReadAccessCandidate> loops,
                                                        const ReadAccessCandidate& candidate,
                                                        std::size_t start = 0U) {
  for (std::size_t index = start; index < loops.size(); ++index) {
    const ReadAccessCandidate& loop = loops[index];
    if (loop.source_position != candidate.source_position ||
        loop.sort_index != candidate.sort_index) {
      continue;
    }
    const auto& old = loop.published.cost;
    const auto& next = candidate.published.cost;
    const bool candidate_dependencies =
        (loop.prerequisites & candidate.prerequisites) == candidate.prerequisites;
    if (loop.published.kind == PhysicalAccessKind::AutomaticIndex &&
        candidate.published.kind == PhysicalAccessKind::IndexScan &&
        candidate.published.equality_term_count != 0U && candidate_dependencies) {
      return index;
    }
    if ((loop.prerequisites & candidate.prerequisites) == loop.prerequisites &&
        old.setup_log_est <= next.setup_log_est && old.run_log_est <= next.run_log_est &&
        old.output_log_est <= next.output_log_est) {
      return std::nullopt;
    }
    if (candidate_dependencies && old.setup_log_est >= next.setup_log_est &&
        old.run_log_est >= next.run_log_est && old.output_log_est >= next.output_log_est) {
      return index;
    }
  }
  return loops.size();
}

[[nodiscard]] bool IsNumericIndexAffinity(TypeAffinity affinity) noexcept {
  return affinity == TypeAffinity::Numeric || affinity == TypeAffinity::Integer ||
         affinity == TypeAffinity::Real;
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

[[nodiscard]] std::expected<std::optional<InListConstraint>, OptimizerError>
ExtractInListConstraint(const BoundQueryView& bound, const BoundSelectCore& core,
                        BoundExpressionId transparent) {
  const auto& payload = bound.expression(transparent).payload;
  if (const auto* in = std::get_if<BoundInExpression>(&payload); in != nullptr && !in->negated) {
    const auto col = LoopColumnOf(bound, core, in->operand);
    if (!col.has_value() || !LoopOperandIdentity(bound, in->operand).has_value()) {
      return std::optional<InListConstraint>{};
    }
    const SourceMask self_bit = SourceBit(col->source_position);
    if (in->query.has_value()) {
      const BoundQueryId sq_id = *in->query;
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
        if (const auto* src_cap = std::get_if<BoundSourceCapture>(&capture); src_cap != nullptr) {
          if (const auto pos = SourcePosition(core.table_sources, src_cap->identity.source);
              pos.has_value()) {
            const SourceMask bit = SourceBit(*pos);
            if (bit == self_bit) {
              return std::optional<InListConstraint>{};
            }
            rhs_mask |= bit;
          }
        } else {
          return std::optional<InListConstraint>{};
        }
      }
      return InListConstraint{
          .column = *col,
          .values = {},
          .subquery = sq_id,
          .affinity = in->affinity,
          .collation = in->collation,
          .rhs_prerequisites = rhs_mask,
          .from_or = false,
      };
    }
    constexpr std::size_t kMaxInListKeys = 1024U;
    if (in->values.empty() || in->values.size() > kMaxInListKeys) {
      return std::optional<InListConstraint>{};
    }
    SourceMask rhs_mask = 0;
    for (const BoundExpressionId val_id : in->values) {
      if (!ExpressionIsDeterministic(bound, val_id) ||
          BoundExpressionContainsQuery(bound.expressions(), val_id)) {
        return std::optional<InListConstraint>{};
      }
      auto mask = ExpressionSourceMask(bound, core.table_sources, val_id);
      if (!mask.has_value()) {
        return std::unexpected(std::move(mask.error()));
      }
      if ((*mask & self_bit) != 0U) {
        return std::optional<InListConstraint>{};
      }
      rhs_mask |= *mask;
    }
    return InListConstraint{
        .column = *col,
        .values = in->values,
        .subquery = std::nullopt,
        .affinity = in->affinity,
        .collation = in->collation,
        .rhs_prerequisites = rhs_mask,
        .from_or = false,
    };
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
        return std::unexpected(std::move(mask.error()));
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

std::optional<std::size_t> SourcePosition(std::span<const BoundTableSource> sources,
                                          BoundSourceId source) noexcept {
  const auto found = std::ranges::find(sources, source, &BoundTableSource::id);
  return found == sources.end() ? std::nullopt
                                : std::optional{static_cast<std::size_t>(found - sources.begin())};
}

OptimizerError OptimizerFailure(OptimizerErrorCode code, std::string_view detail) {
  return OptimizerError{.code = code, .detail = std::string{detail}};
}

OptimizerError InvariantFailure(std::string_view detail) {
  return OptimizerFailure(OptimizerErrorCode::InternalInvariant, detail);
}

bool OrderingTermsEqual(const BoundOrderingTerm& left, const BoundOrderingTerm& right) noexcept {
  return left.expression == right.expression && left.collation == right.collation &&
         left.order == right.order && left.null_placement == right.null_placement &&
         left.result_column == right.result_column &&
         left.explicit_collation == right.explicit_collation;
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

std::expected<void, OptimizerError> ReduceNativeJoins(const BoundQueryView& bound,
                                                      const BoundSelectCore& core,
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
        NativeNonNullRowProof{bound, core, joins, core.table_sources[position].id, right}.Run();
    if (!proved.has_value()) {
      return std::unexpected(std::move(proved.error()));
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

std::expected<void, OptimizerError> PrepareLoopTerms(const BoundQueryView& bound,
                                                     const BoundSelectCore& core,
                                                     std::span<const SourceJoinKind> joins,
                                                     std::span<ReadPredicateTerm> terms) {
  for (ReadPredicateTerm& term : terms) {
    const auto transparent = TransparentPredicateId(bound, term.predicate);
    if (!IsValidExpressionId(bound, transparent)) {
      return std::unexpected(InvariantFailure("loop term has an invalid expression"));
    }
    const auto analyze_operand = [&](BoundExpressionId operand, SourceMask& mask_out,
                                     std::optional<LoopColumnReference>& col_out,
                                     bool& is_col_out) -> std::expected<void, OptimizerError> {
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
                  InvariantFailure("expression has invalid source dependencies"));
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
                           : bound_column.catalog_column;
              if (!column.has_value()) {
                col_out = std::nullopt;
                return {};
              }
            }
            col_out = LoopColumnReference{.source_position = *source_pos, .column = column};
            return {};
          }
        }
      }
      auto mask = ExpressionSourceMask(bound, core.table_sources, operand);
      if (!mask.has_value()) {
        return std::unexpected(std::move(mask.error()));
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
      if (!low.has_value()) {
        return std::unexpected(std::move(low.error()));
      }
      if (!high.has_value()) {
        return std::unexpected(std::move(high.error()));
      }
      term.between = between;
      term.left_prerequisites = *low;
      term.right_prerequisites = *high;
      term.prerequisites = operand_mask | *low | *high;
    } else {
      auto prerequisites = ExpressionSourceMask(bound, core.table_sources, term.predicate);
      if (!prerequisites.has_value()) {
        return std::unexpected(std::move(prerequisites.error()));
      }
      term.prerequisites = *prerequisites;
      term.like_prefix = ExtractLikePrefixConstraint(bound, core, transparent);
      if (!term.like_prefix.has_value()) {
        auto in_list = ExtractInListConstraint(bound, core, transparent);
        if (!in_list.has_value()) {
          return std::unexpected(std::move(in_list.error()));
        }
        term.in_list = std::move(*in_list);
      }
    }
    term.truth_probability = PredicateTruthProbability(bound, term.predicate);
    if (const auto origin = bound.expression(transparent).properties.on_origin;
        origin.has_value()) {
      const auto position = origin->source_ordinal();
      if (position == 0U || position >= core.table_sources.size()) {
        return std::unexpected(InvariantFailure("ON term has an invalid native source owner"));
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
    term.equivalence = TermIsEquivalence(bound, core, joins, term);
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
          .conjunct_position = position++,
          .origin =
              owner.has_value() ? PhysicalPredicateOrigin::On : PhysicalPredicateOrigin::Where,
          .on_source = owner,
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
        .single_row = false,
        .id = source.id,
        .source_kind = BoundSourceKind::SchemaTable,
        .table = std::nullopt,
        .root_page = RootPageId{1},
        .estimated_rows = kDefaultEstimatedRows,
        .estimated_row_size = 1,
        .rowid_eligible = true,
    };
  }
  if (source.kind == BoundSourceKind::VirtualTable) {
    return SourceInfo{
        .single_row = false,
        .id = source.id,
        .source_kind = BoundSourceKind::VirtualTable,
        .table = std::nullopt,
        .subquery = std::nullopt,
        .root_page = RootPageId{},
        .estimated_rows = kDefaultEstimatedRows,
        .estimated_row_size = 1,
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
        .single_row = false,
        .id = source.id,
        .source_kind = source.kind,
        .table = std::nullopt,
        .subquery = source.subquery,
        .root_page = RootPageId{},
        .estimated_rows = estimated,
        .estimated_row_size = 1,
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
      .single_row = false,
      .id = source.id,
      .source_kind = BoundSourceKind::CatalogTable,
      .table = table_id,
      .root_page = table.root_page,
      .estimated_rows = estimated_rows,
      .estimated_row_size = row_size,
      .estimated_row_size_log_est = std::max<LogEst>(ToLogEst(row_size), 1),
      .rowid_eligible = !table.without_rowid,
  };
}

SourceInfo ResolveCoreSource(const BoundQueryView& bound_select, std::size_t core_index) {
  const auto& core = std::get<BoundSelectCore>(bound_select.query_cores()[core_index]);
  if (core.table_sources.empty()) {
    return SourceInfo{
        .single_row = true,
        .source_kind = BoundSourceKind::CatalogTable,
        .table = std::nullopt,
        .root_page = RootPageId{},
        .estimated_rows = 1,
        .estimated_row_size = 1,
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

  constexpr std::size_t kInlineConjuncts = 16U;
  std::array<std::uint32_t, kInlineConjuncts> inline_terms{};
  std::size_t inline_count = 0U;
  std::vector<BoundExpressionId> overflow_terms;
  const std::size_t total = CountConjuncts(bound_select, *where);
  const bool use_inline = total <= kInlineConjuncts;
  if (use_inline) {
    auto collector = [&](BoundExpressionId term) noexcept {
      inline_terms[inline_count++] = term.value();
      return true;
    };
    static_cast<void>(VisitConjuncts(bound_select, *where, &collector));
  } else {
    overflow_terms.reserve(total);
    CollectConjuncts(bound_select, *where, &overflow_terms);
  }
  const std::size_t term_count = use_inline ? inline_count : overflow_terms.size();
  const auto term_at = [&](std::size_t idx) noexcept -> BoundExpressionId {
    return use_inline ? BoundExpressionId{inline_terms[idx]} : overflow_terms[idx];
  };

  if (source.single_row) {
    analysis.guards.reserve(term_count);
    for (std::size_t index = 0U; index < term_count; ++index) {
      const BoundExpressionId term = term_at(index);
      const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, term);
      if (truth.has_value() && *truth == SqlTruthValue::True) {
        continue;
      }
      analysis.guards.push_back(term);
    }
    return analysis;
  }

  analysis.terms.reserve(term_count);
  for (std::size_t index = 0U; index < term_count; ++index) {
    const BoundExpressionId term = term_at(index);
    const std::optional<SqlTruthValue> truth = ConstantTruth(bound_select, term);
    if (truth.has_value() && *truth == SqlTruthValue::True) {
      continue;
    }
    if (IsStatementGuard(bound_select, term)) {
      analysis.guards.push_back(term);
    } else {
      analysis.terms.push_back(ReadPredicateTerm{
          .predicate = term,
          .conjunct_position = index,
      });
    }
  }
  return analysis;
}

std::uint64_t DerivedTableRowSize(const CatalogTable& table) noexcept {
  if (table.derived_row_size != 0U) [[likely]] {
    return table.derived_row_size;
  }
  std::uint64_t units = 0;
  for (const CatalogColumn& column : table.columns) {
    units = SaturatingAdd(units, AffinityWidthUnits(column.affinity));
  }
  if (!table.rowid_alias.has_value()) {
    units = SaturatingAdd(units, 1);
  }
  return SaturatingMultiply(units, 4);
}

std::uint64_t DerivedIndexRowSize(const CatalogSnapshot& catalog,
                                  const CatalogIndex& index) noexcept {
  if (index.derived_row_size != 0U) [[likely]] {
    return index.derived_row_size;
  }
  const CatalogTable& table = catalog.table(index.table);
  std::uint64_t units = 0;
  for (const CatalogIndexTerm& term : index.terms) {
    if (const auto* column = std::get_if<ColumnId>(&term.target);
        column != nullptr && column->value < table.columns.size()) {
      units = SaturatingAdd(units, AffinityWidthUnits(table.columns[column->value].affinity));
    } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
      units = SaturatingAdd(units, 1);
    } else {
      units = SaturatingAdd(units, 5);
    }
  }
  return SaturatingMultiply(units, 4);
}

bool IsSupportedIndexShape(const BoundQueryView& bound_select, const CatalogTable& table,
                           const CatalogIndex& index) noexcept {
  if (index.standard_builtin_shape && bound_select.has_all_core_collations()) [[likely]] {
    return true;
  }
  if (index.key_term_count == 0U ||
      index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
      index.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  if (table.without_rowid) {
    if (index.key_term_count > index.terms.size()) {
      return false;
    }
  } else {
    if (index.key_term_count >= index.terms.size() ||
        index.terms.size() != index.key_term_count + 1U ||
        !std::holds_alternative<RowIdIndexTerm>(index.terms.back().target)) {
      return false;
    }
  }
  for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
    const CatalogIndexTerm& term = index.terms[term_index];
    if (!IsRegisteredCollation(bound_select, term.collation_name)) {
      return false;
    }
    if (term_index < index.key_term_count) {
      if (const auto* column = std::get_if<ColumnId>(&term.target); column != nullptr) {
        if (column->value >= table.columns.size() || table.columns[column->value].is_virtual()) {
          return false;
        }
      } else if (!std::holds_alternative<SchemaExpression>(term.target)) {
        return false;
      }
    } else if (table.without_rowid) {
      const auto* column = std::get_if<ColumnId>(&term.target);
      if (column == nullptr || column->value >= table.columns.size() ||
          table.columns[column->value].is_virtual()) {
        return false;
      }
    }
  }
  return true;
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

namespace {

[[nodiscard]] RequiredSourceValues DiscoverRequiredSourceValuesImpl(
    const BoundQueryView& bound_select, BoundSourceId source_id, std::size_t column_count,
    std::optional<std::size_t> source_column_begin, std::span<const ReadPredicateTerm> predicates,
    const SmallBitset& selected_terms, const BoundSelectCore* select_core,
    const CatalogIndex* covering_index,
    std::vector<PhysicalCoveringIndexExpression>* covering_expressions) {
  RequiredSourceValues required{.columns = SmallBitset{column_count}};
  SmallBitset& required_columns = required.columns;
  bool& required_rowid = required.rowid;
  const auto mark = [&](BoundExpressionId expr) {
    MarkRequiredSourceValues(bound_select, source_id, expr, &required_columns, &required_rowid,
                             source_column_begin, covering_index, covering_expressions);
  };
  const bool joined = select_core != nullptr && select_core->table_sources.size() > 1U;
  for (std::size_t index_value = 0; index_value < predicates.size(); ++index_value) {
    if (index_value >= selected_terms.size() || !selected_terms.Test(index_value)) {
      mark(predicates[index_value].predicate);
    }
  }
  if (joined) {
    for (const BoundTableSource& source : select_core->table_sources) {
      for (const BoundVirtualArgument& arg : source.virtual_arguments) {
        mark(arg.expression);
      }
      if (const std::optional<BoundExpressionId> on_expr = source.on; on_expr.has_value()) {
        mark(*on_expr);
      }
    }
    if (select_core->where.has_value()) {
      mark(*select_core->where);
    }
  }
  if (select_core != nullptr && select_core->aggregate.has_value()) {
    const BoundAggregateProgram& aggregate = *select_core->aggregate;
    if (aggregate.group_by.empty()) {
      for (const BoundAggregateInvocationId id : aggregate.invocations) {
        const BoundAggregateInvocation& invocation =
            bound_select.aggregate_invocations()[id.value()];
        for (const BoundExpressionId argument : invocation.arguments) {
          mark(argument);
        }
        if (invocation.filter.has_value()) {
          mark(*invocation.filter);
        }
        if (bound_select.aggregate_functions()[invocation.function.value()].extremum ==
            BoundAggregateExtremumKind::None) {
          for (const BoundOrderingTerm& term : invocation.order_by) {
            mark(term.expression);
          }
        }
      }
    } else {
      for (const BoundExpressionId expression : aggregate.source_leaves) {
        mark(expression);
      }
    }
    for (const BoundExpressionId expression : aggregate.representative_leaves) {
      mark(expression);
    }
  } else if (BoundQueryRequiresResultValues(bound_select.query(), bound_select.expressions())) {
    const std::span<const BoundResultColumn> results =
        select_core != nullptr ? std::span<const BoundResultColumn>{select_core->result_columns}
                               : bound_select.result_columns();
    for (const BoundResultColumn& result : results) {
      mark(result.expression);
    }
  }
  if (select_core == nullptr || !select_core->aggregate.has_value() || joined) {
    for (const BoundOrderingTerm& ordering : bound_select.order_by()) {
      mark(ordering.expression);
    }
  }
  return required;
}

}  // namespace

RequiredSourceValues DiscoverRequiredSourceValues(const BoundQueryView& bound_select,
                                                  BoundSourceId source_id,
                                                  const CatalogTable& table,
                                                  std::span<const ReadPredicateTerm> predicates,
                                                  const SmallBitset& selected_terms,
                                                  const BoundSelectCore* select_core) {
  return DiscoverRequiredSourceValuesImpl(bound_select, source_id, table.columns.size(),
                                          std::nullopt, predicates, selected_terms, select_core,
                                          nullptr, nullptr);
}

RequiredSourceValues DiscoverRequiredSubqueryValues(const BoundQueryView& bound_select,
                                                    const BoundTableSource& source,
                                                    std::span<const ReadPredicateTerm> predicates,
                                                    const SmallBitset& selected_terms,
                                                    const BoundSelectCore* select_core) {
  return DiscoverRequiredSourceValuesImpl(bound_select, source.id, source.source_column_count,
                                          source.source_column_begin, predicates, selected_terms,
                                          select_core, nullptr, nullptr);
}

bool IsCoveringIndex(const BoundQueryView& bound_select, BoundSourceId source_id,
                     const CatalogTable& table, const CatalogIndex& index,
                     std::span<const ReadPredicateTerm> predicates,
                     const SmallBitset& selected_terms, const BoundSelectCore* select_core,
                     std::vector<PhysicalCoveringIndexExpression>* covering_expressions,
                     bool allow_expr_substitution,
                     const RequiredSourceValues* precomputed_required) {
  if (covering_expressions != nullptr) {
    covering_expressions->clear();
  }
  const bool has_expr_term =
      allow_expr_substitution && std::ranges::any_of(index.terms, [](const CatalogIndexTerm& term) {
        return std::holds_alternative<SchemaExpression>(term.target);
      });
  std::vector<PhysicalCoveringIndexExpression> matched_exprs;
  std::optional<RequiredSourceValues> computed_required;
  const RequiredSourceValues* required_ptr =
      (!has_expr_term && precomputed_required != nullptr && selected_terms.NoneSet())
          ? precomputed_required
          : nullptr;
  if (required_ptr == nullptr) {
    computed_required = DiscoverRequiredSourceValuesImpl(
        bound_select, source_id, table.columns.size(), std::nullopt, predicates, selected_terms,
        select_core, has_expr_term ? &index : nullptr, has_expr_term ? &matched_exprs : nullptr);
    required_ptr = &*computed_required;
  }
  const RequiredSourceValues& required = *required_ptr;
  SmallBitset covered_columns{table.columns.size()};
  bool covered_rowid = false;
  for (const CatalogIndexTerm& term : index.terms) {
    if (const auto* column = std::get_if<ColumnId>(&term.target);
        column != nullptr && column->value < covered_columns.size()) {
      covered_columns.Set(column->value);
    } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
      covered_rowid = true;
    }
  }
  if (table.rowid_alias.has_value() && covered_rowid) {
    covered_columns.Set(table.rowid_alias->value);
  }
  if (!required.columns.SubsetOf(covered_columns)) {
    return false;
  }
  if (required.rowid && !covered_rowid) {
    return false;
  }
  if (covering_expressions != nullptr && !matched_exprs.empty()) {
    std::ranges::sort(matched_exprs);
    const auto dup = std::ranges::unique(matched_exprs);
    matched_exprs.erase(dup.begin(), dup.end());
    *covering_expressions = std::move(matched_exprs);
  }
  return true;
}

bool IsNullLiteral(const BoundQueryView& bound_select, BoundExpressionId id) noexcept {
  id = TransparentPredicateId(bound_select, id);
  if (!IsValidExpressionId(bound_select, id)) {
    return false;
  }
  const auto* literal = std::get_if<BoundLiteralExpression>(&bound_select.expression(id).payload);
  return literal != nullptr && literal->value.type() == SqlValueType::Null;
}

LogEst DefaultPrefixLogEst(std::size_t equality_count) noexcept {
  constexpr std::array<LogEst, 6> kDefaults{33, 32, 30, 28, 26, 23};
  return kDefaults[std::min(equality_count, kDefaults.size()) - 1U];
}

std::uint64_t IndexCardinality(const CatalogIndex& index, std::uint64_t table_rows) noexcept {
  if (index.statistics.has_stat1 && !index.statistics.rows_per_prefix.empty()) {
    return index.statistics.rows_per_prefix.front();
  }
  if (index.partial_predicate.has_value()) {
    return std::max<std::uint64_t>(1U, table_rows / 4U);
  }
  return table_rows;
}

AccessPathCost ScanCost(std::uint64_t rows) noexcept {
  const LogEst output = ToLogEst(rows);
  return AccessPathCost{
      .run_log_est = output + kTableScanCostBias,
      .output_log_est = output,
  };
}

AccessPathCost RowIdCost(std::uint64_t rows, bool shortcut) noexcept {
  return AccessPathCost{
      .run_log_est = shortcut ? kRowIdShortcutCost
                              : AddLogEst(LogEstLogarithm(ToLogEst(rows)), kTableScanCostBias),
      .output_log_est = shortcut ? kShortcutOutput : 0,
  };
}

bool IsOneRowIndexLookup(const BoundQueryView& bound_select,
                         const IndexCandidateNode& node) noexcept {
  if (IndexHasInSource(node)) {
    return false;
  }
  const CatalogIndex& index = bound_select.catalog()->index(node.index);
  return index.unique && node.equalities.size() == index.key_term_count &&
         std::ranges::all_of(node.equalities, [&](const PhysicalIndexEquality& equality) {
           return equality.reject_null ||
                  (index.unique_not_null && !IsNullLiteral(bound_select, equality.key));
         });
}

AccessPathCandidate PublishIndexCandidate(const BoundQueryView& bound_select,
                                          const SourceInfo& source, const IndexCandidatePlan& plan,
                                          bool allow_shortcut,
                                          std::optional<LogEst> output_estimate) noexcept {
  const CatalogSnapshot& catalog = *bound_select.catalog();
  const CatalogIndex& index = catalog.index(plan.node.index);
  const std::uint64_t index_rows = IndexCardinality(index, source.estimated_rows);
  const std::uint64_t row_size = index.statistics.average_row_size.value_or(
      index.derived_row_size != 0U ? index.derived_row_size : DerivedIndexRowSize(catalog, index));
  LogEst output = output_estimate.has_value()
                      ? *output_estimate
                      : EstimateIndexOutputLogEst(bound_select, index, plan.node, index_rows);
  LogEst in_keys_log = 0;
  bool has_in_source = false;
  for (const PhysicalIndexEquality& equality : plan.node.equalities) {
    if (equality.in_source.has_value()) {
      has_in_source = true;
      in_keys_log = EstimateInKeyCountLogEst(bound_select, *equality.in_source);
      break;
    }
  }
  const bool constrained = !plan.node.equalities.empty() || plan.node.range.has_value();
  const LogEst index_rows_log =
      (constrained || (has_in_source && !output_estimate.has_value())) ? ToLogEst(index_rows) : 0;
  if (has_in_source && !output_estimate.has_value()) {
    output = std::min(index_rows_log, output + in_keys_log);
  }
  const LogEst table_width = source.estimated_row_size_log_est;
  LogEst setup = has_in_source ? (in_keys_log + kLogEstScale) : 0;
  LogEst run =
      output + kIndexScanCostBase + (kIndexWidthCostScale * ToLogEst(row_size)) / table_width;
  if (constrained) {
    run = AddLogEst(LogEstLogarithm(index_rows_log) + in_keys_log, run);
  }
  if (plan.node.like_blob_fallback) {
    run += 3;
  }
  if (!plan.node.covering) {
    run = AddLogEst(run, output + kTableScanCostBias);
  }
  if (allow_shortcut && !has_in_source && !plan.node.like_blob_fallback &&
      IsUniqueLookupShortcut(bound_select, plan.node)) {
    run = kUniqueShortcutCost;
    output = kShortcutOutput;
    setup = 0;
  }
  return AccessPathCandidate{
      .kind = PhysicalAccessKind::IndexScan,
      .cost =
          AccessPathCost{
              .setup_log_est = setup,
              .run_log_est = run,
              .output_log_est = output,
          },
      .index = plan.node.index,
      .covering = plan.node.covering,
      .equality_term_count = static_cast<std::uint32_t>(plan.node.equalities.size()),
      .range_bound_count = static_cast<std::uint32_t>(
          plan.node.range.has_value()
              ? static_cast<std::size_t>(plan.node.range->lower.has_value()) +
                    static_cast<std::size_t>(plan.node.range->upper.has_value())
              : 0U),
  };
}

bool PreferCandidate(const AccessPathCandidate& candidate,
                     const AccessPathCandidate& selected) noexcept {
  return candidate.cost.run_log_est < selected.cost.run_log_est ||
         (candidate.cost.run_log_est == selected.cost.run_log_est &&
          candidate.cost.output_log_est < selected.cost.output_log_est);
}

bool LoopUsesTerm(const ReadAccessCandidate& loop, std::size_t term) {
  bool used = false;
  VisitLoopTerms(loop, [&](std::size_t selected) { used = used || selected == term; });
  return used;
}

std::size_t LoopTermCount(const ReadAccessCandidate& loop) noexcept {
  return loop.published.kind == PhysicalAccessKind::RowIdLookup
             ? 1U
             : static_cast<std::size_t>(loop.published.equality_term_count) +
                   loop.published.range_bound_count;
}

bool InsertWhereLoop(WhereLoopPlan& plan, ReadAccessCandidate& candidate, std::size_t& budget) {
  if (budget == 0U) {
    plan.search_limited = true;
    return false;
  }
  --budget;
  AdjustLoopSubsetCost(plan.loops, candidate);
  const auto replacement = FindLesserLoop(plan.loops, candidate);
  if (!replacement.has_value()) {
    return true;
  }
  if (*replacement == plan.loops.size()) {
    plan.loops.push_back(candidate);
    return true;
  }
  plan.loops[*replacement] = candidate;
  std::size_t tail = *replacement + 1U;
  while (tail < plan.loops.size()) {
    const auto superseded = FindLesserLoop(plan.loops, candidate, tail);
    if (!superseded.has_value() || *superseded == plan.loops.size()) {
      break;
    }
    tail = *superseded;
    plan.loops.erase(plan.loops.begin() + static_cast<std::ptrdiff_t>(tail));
  }
  return true;
}

bool InsertWhereLoop(WhereLoopPlan& plan, ReadAccessCandidate&& candidate, std::size_t& budget) {
  if (budget == 0U) {
    plan.search_limited = true;
    return false;
  }
  --budget;
  AdjustLoopSubsetCost(plan.loops, candidate);
  const auto replacement = FindLesserLoop(plan.loops, candidate);
  if (!replacement.has_value()) {
    return true;
  }
  if (*replacement == plan.loops.size()) {
    plan.loops.push_back(std::move(candidate));
    return true;
  }
  plan.loops[*replacement] = std::move(candidate);
  std::size_t tail = *replacement + 1U;
  while (tail < plan.loops.size()) {
    const auto superseded = FindLesserLoop(plan.loops, plan.loops[*replacement], tail);
    if (!superseded.has_value() || *superseded == plan.loops.size()) {
      break;
    }
    tail = *superseded;
    plan.loops.erase(plan.loops.begin() + static_cast<std::ptrdiff_t>(tail));
  }
  return true;
}

bool IsJoinBarrier(SourceJoinKind join) noexcept {
  return join == SourceJoinKind::Cross || SourceJoinPreservesLeft(join) ||
         SourceJoinPreservesRight(join);
}

std::size_t ComputePathWidth(WhereLoopPlan& plan, const BoundSelectCore& core) {
  constexpr std::size_t kGeneralPaths = 12;
  constexpr std::size_t kStarPaths = 18;
  const std::size_t count = core.table_sources.size();
  const auto joins = plan.JoinKinds(count);
  if (count <= 1U) {
    return 1;
  }
  if (count == 2U) {
    return 5;
  }
  if (count == 3U) {
    return 6;
  }
  SourceMask self_joins = 0;
  std::size_t start = 0;
  for (std::size_t fact = 0; fact < count; ++fact) {
    const auto& fact_source = core.table_sources[fact];
    const SourceMask fact_mask = SourceBit(fact);
    if (IsJoinBarrier(joins[fact])) {
      if (fact + 3U > count) {
        break;
      }
      while (start < plan.loops.size() && plan.loops[start].source_position <= fact) {
        ++start;
      }
    }
    SourceMask dimensions = 0;
    std::size_t dimension_count = 0;
    for (std::size_t index = start; index < plan.loops.size(); ++index) {
      const auto& loop = plan.loops[index];
      const auto& source = core.table_sources[loop.source_position];
      if (IsJoinBarrier(joins[loop.source_position])) {
        break;
      }
      const SourceMask mask = SourceBit(loop.source_position);
      if ((loop.prerequisites & fact_mask) != 0U && (mask & dimensions) == 0U &&
          (mask & self_joins) == 0U) {
        if (source.kind == fact_source.kind && source.table == fact_source.table &&
            source.subquery == fact_source.subquery) {
          self_joins |= fact_mask;
        } else {
          ++dimension_count;
          dimensions |= mask;
        }
      }
    }
    if (dimension_count <= 2U) {
      continue;
    }
    plan.star_used = true;
    LogEst maximum = std::numeric_limits<LogEst>::lowest();
    for (std::size_t index = start; index < plan.loops.size(); ++index) {
      const auto& loop = plan.loops[index];
      if (loop.source_position > fact) {
        break;
      }
      if (loop.source_position == fact) {
        maximum = std::max(maximum, loop.published.cost.run_log_est);
      }
    }
    if (maximum < std::numeric_limits<LogEst>::max()) {
      ++maximum;
    }
    for (std::size_t index = start; index < plan.loops.size(); ++index) {
      auto& loop = plan.loops[index];
      if ((SourceBit(loop.source_position) & dimensions) != 0U && LoopTermCount(loop) == 0U) {
        loop.published.cost.run_log_est = std::max(loop.published.cost.run_log_est, maximum);
      }
    }
  }
  return plan.star_used ? kStarPaths : kGeneralPaths;
}

bool LoopIsNoBetter(const BoundQueryView& bound, const ReadAccessCandidate& candidate,
                    const ReadAccessCandidate& baseline) noexcept {
  if (candidate.published.kind != PhysicalAccessKind::IndexScan ||
      baseline.published.kind != PhysicalAccessKind::IndexScan) {
    return true;
  }
  const auto width = [&](const ReadAccessCandidate& loop) {
    const auto& index = bound.catalog()->index(*loop.published.index);
    return ToLogEst(index.statistics.average_row_size.value_or(
        index.derived_row_size != 0U ? index.derived_row_size
                                     : DerivedIndexRowSize(*bound.catalog(), index)));
  };
  return width(candidate) >= width(baseline);
}

bool IndexAffinityMatches(TypeAffinity comparison, TypeAffinity column) noexcept {
  if (comparison == TypeAffinity::Text) {
    return column == TypeAffinity::Text;
  }
  return !IsNumericIndexAffinity(comparison) || IsNumericIndexAffinity(column);
}

TypeAffinity IndexProbeAffinity(const BoundQueryView& bound, BoundExpressionId key,
                                TypeAffinity column) noexcept {
  const TypeAffinity operand = bound.expression(key).properties.affinity;
  if (operand != TypeAffinity::None && column != TypeAffinity::None) {
    return IsNumericIndexAffinity(operand) || IsNumericIndexAffinity(column) ? TypeAffinity::Numeric
                                                                             : TypeAffinity::Blob;
  }
  return operand == TypeAffinity::None ? column : operand;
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
            : bound_column.catalog_column;
    if (!column.has_value()) {
      return std::nullopt;
    }
  }
  return LoopColumnReference{.source_position = *source, .column = column};
}

bool IsSmallIntegerKey(const BoundQueryView& bound, BoundExpressionId key) {
  key = TransparentPredicateId(bound, key);
  if (const auto* unary = std::get_if<BoundUnaryExpression>(&bound.expression(key).payload);
      unary != nullptr && (unary->operation == BoundUnaryOperation::Positive ||
                           unary->operation == BoundUnaryOperation::Negative)) {
    key = TransparentPredicateId(bound, unary->operand);
  }
  if (std::holds_alternative<BoundLiteralTokenExpression>(bound.expression(key).payload)) {
    const auto value = BoundExpressionIntegerLiteralValue(bound.expressions(), key);
    return value.has_value() && *value >= -1 && *value <= 1;
  }
  const auto* literal = std::get_if<BoundLiteralExpression>(&bound.expression(key).payload);
  if (literal == nullptr || literal->value.type() != SqlValueType::Integer) {
    return false;
  }
  const auto integer = literal->value.integer_value();
  if (!integer.has_value()) {
    return false;
  }
  const auto value = *integer;
  return value >= -1 && value <= 1;
}

bool HasMinMaxOrder(const BoundQueryView& bound, const BoundSelectCore& core) {
  if (!core.aggregate.has_value()) {
    return false;
  }
  const auto& aggregate = *core.aggregate;
  if (!aggregate.group_by.empty()) {
    return true;
  }
  if (aggregate.having.has_value() || aggregate.invocations.size() != 1U) {
    return false;
  }
  const auto& invocation = bound.aggregate_invocations()[aggregate.invocations[0].value()];
  return !invocation.distinct && invocation.order_by.empty() && !invocation.filter.has_value() &&
         invocation.arguments.size() == 1U &&
         bound.aggregate_functions()[invocation.function.value()].extremum !=
             BoundAggregateExtremumKind::None;
}

bool RequestsInputDistinct(const BoundQueryView& bound, const BoundSelectCore& core,
                           std::size_t ordered_terms) noexcept {
  if (core.aggregate.has_value()) {
    const auto& invocations = core.aggregate->invocations;
    return invocations.size() == 1U &&
           bound.aggregate_invocations()[invocations[0].value()].distinct;
  }
  return core.quantifier == SelectQuantifier::Distinct && ordered_terms <= kMaximumOrderedTerms &&
         BoundQueryRequiresResultValues(bound.query(), bound.expressions());
}

namespace {

[[nodiscard]] std::optional<InListConstraint> ExtractExpressionInListConstraint(
    const BoundQueryView& bound, const BoundSelectCore& core, std::size_t source_position,
    TableId table_id, const SchemaExpression& schema_expr, BoundExpressionId predicate) {
  const BoundExpressionId transparent = TransparentPredicateId(bound, predicate);
  if (!IsValidExpressionId(bound, transparent)) {
    return std::nullopt;
  }
  const auto* in = std::get_if<BoundInExpression>(&bound.expression(transparent).payload);
  if (in == nullptr || in->negated) {
    return std::nullopt;
  }
  const BoundSourceId source_id = core.table_sources[source_position].id;
  if (!BoundExpressionMatchesIndexExpression(bound, source_id, table_id, schema_expr,
                                             in->operand)) {
    return std::nullopt;
  }
  const SourceMask self_bit = SourceBit(source_position);
  if (in->query.has_value()) {
    const BoundQueryId sq_id = *in->query;
    if (sq_id.value() == 0U || sq_id.value() >= bound.owner().query_count()) {
      return std::nullopt;
    }
    const BoundQuery& sq = bound.owner().query(sq_id);
    if (sq.destination != BoundQueryDestination::Membership || sq.output_columns.size() != 1U ||
        sq.recursive != nullptr || sq.window != nullptr) {
      return std::nullopt;
    }
    SourceMask rhs_mask = 0;
    for (const BoundQueryCapture& capture : sq.captures) {
      const auto* src_cap = std::get_if<BoundSourceCapture>(&capture);
      if (src_cap == nullptr) {
        return std::nullopt;
      }
      if (const auto pos = SourcePosition(core.table_sources, src_cap->identity.source);
          pos.has_value()) {
        const SourceMask bit = SourceBit(*pos);
        if (bit == self_bit) {
          return std::nullopt;
        }
        rhs_mask |= bit;
      }
    }
    return InListConstraint{
        .column = LoopColumnReference{.source_position = source_position},
        .values = {},
        .subquery = sq_id,
        .affinity = in->affinity,
        .collation = in->collation,
        .rhs_prerequisites = rhs_mask,
        .from_or = false,
    };
  }
  constexpr std::size_t kMaxInListKeys = 1024U;
  if (in->values.empty() || in->values.size() > kMaxInListKeys) {
    return std::nullopt;
  }
  SourceMask rhs_mask = 0;
  for (const BoundExpressionId val_id : in->values) {
    if (!ExpressionIsDeterministic(bound, val_id) ||
        BoundExpressionContainsQuery(bound.expressions(), val_id)) {
      return std::nullopt;
    }
    auto mask = ExpressionSourceMask(bound, core.table_sources, val_id);
    if (!mask.has_value() || (*mask & self_bit) != 0U) {
      return std::nullopt;
    }
    rhs_mask |= *mask;
  }
  return InListConstraint{
      .column = LoopColumnReference{.source_position = source_position},
      .values = in->values,
      .subquery = std::nullopt,
      .affinity = in->affinity,
      .collation = in->collation,
      .rhs_prerequisites = rhs_mask,
      .from_or = false,
  };
}

}  // namespace

std::vector<LoopConstraintMatch> CollectExpressionIndexMatches(
    const BoundQueryView& bound, const BoundSelectCore& core, std::span<const SourceJoinKind> joins,
    std::span<const ReadPredicateTerm> terms, std::size_t source_position,
    const CatalogIndexTerm& index_term, SourceMask available) {
  std::vector<LoopConstraintMatch> matches;
  const auto& decl = core.table_sources[source_position];
  const TableId table_id = AssumePresent(decl.table);
  const CatalogTable& table = bound.catalog()->table(table_id);
  const auto& schema_expr = std::get<SchemaExpression>(index_term.target);
  const TypeAffinity term_affinity = IndexTermAffinity(*bound.catalog(), table, index_term);
  const SourceMask self_bit = SourceBit(source_position);
  const auto try_cmp = [&](std::size_t term_index, bool commuted) {
    const auto& term = terms[term_index];
    const auto& comparison = *term.comparison;
    const BoundExpressionId lhs = commuted ? comparison.right : comparison.left;
    if (!BoundExpressionMatchesIndexExpression(bound, decl.id, table_id, schema_expr, lhs)) {
      return;
    }
    const auto operation =
        commuted ? ReverseComparison(comparison.comparison) : comparison.comparison;
    IndexConstraintMatch constraint{
        .key = commuted ? comparison.left : comparison.right,
        .predicate = term.predicate,
        .conjunct_position = term.conjunct_position,
    };
    switch (operation) {
      case SqlComparison::Equal:
        break;
      case SqlComparison::Is:
        constraint.reject_null = false;
        break;
      case SqlComparison::Greater:
      case SqlComparison::GreaterEqual:
        constraint.kind = IndexConstraintKind::Lower;
        constraint.inclusive = operation == SqlComparison::GreaterEqual;
        break;
      case SqlComparison::Less:
      case SqlComparison::LessEqual:
        constraint.kind = IndexConstraintKind::Upper;
        constraint.inclusive = operation == SqlComparison::LessEqual;
        break;
      case SqlComparison::NotEqual:
      case SqlComparison::IsNot:
        return;
    }
    const SourceMask prereqs =
        (commuted ? term.left_prerequisites : term.right_prerequisites) | term.key_floor;
    if ((prereqs & ~available) != 0U || (prereqs & self_bit) != 0U ||
        !ConstraintCompatibleWithSource(core, source_position, joins, term)) {
      return;
    }
    const bool null_test = !constraint.reject_null && IsNullLiteral(bound, constraint.key);
    if (!null_test && (!IndexAffinityMatches(comparison.affinity, term_affinity) ||
                       !CatalogNamesEqual(bound.collations()[comparison.collation.value()].name,
                                          index_term.collation_name))) {
      return;
    }
    matches.push_back(LoopConstraintMatch{
        .constraint = std::move(constraint),
        .term = term_index,
        .prerequisites = prereqs,
    });
  };
  const bool outer_in_barrier = SourceJoinPreservesLeft(joins[source_position]) ||
                                SourceJoinPreservesRight(joins[source_position]) ||
                                SourceIsLeftOfRightJoin(joins, source_position);
  for (std::size_t term_index = 0U; term_index < terms.size(); ++term_index) {
    const auto& term = terms[term_index];
    if (term.comparison != nullptr) {
      try_cmp(term_index, false);
      try_cmp(term_index, true);
      continue;
    }
    if (term.between != nullptr) {
      const BoundBetweenExpression& between = *term.between;
      const SourceMask prereqs =
          term.left_prerequisites | term.right_prerequisites | term.key_floor;
      if ((prereqs & ~available) != 0U || (prereqs & self_bit) != 0U ||
          !ConstraintCompatibleWithSource(core, source_position, joins, term) ||
          !BoundExpressionMatchesIndexExpression(bound, decl.id, table_id, schema_expr,
                                                 between.operand) ||
          !IndexAffinityMatches(between.low_affinity, term_affinity) ||
          !IndexAffinityMatches(between.high_affinity, term_affinity) ||
          !CatalogNamesEqual(bound.collations()[between.low_collation.value()].name,
                             index_term.collation_name) ||
          !CatalogNamesEqual(bound.collations()[between.high_collation.value()].name,
                             index_term.collation_name)) {
        continue;
      }
      matches.push_back(LoopConstraintMatch{
          .constraint =
              IndexConstraintMatch{
                  .kind = IndexConstraintKind::Between,
                  .key = between.low,
                  .upper_key = between.high,
                  .predicate = term.predicate,
                  .conjunct_position = term.conjunct_position,
                  .inclusive = true,
              },
          .term = term_index,
          .prerequisites = prereqs,
      });
      continue;
    }
    if (outer_in_barrier || !ConstraintCompatibleWithSource(core, source_position, joins, term)) {
      continue;
    }
    auto in = ExtractExpressionInListConstraint(bound, core, source_position, table_id, schema_expr,
                                                term.predicate);
    if (!in.has_value()) {
      continue;
    }
    const SourceMask prereqs = in->rhs_prerequisites | term.key_floor;
    const std::string_view coll_name =
        in->collation.value() < bound.collations().size()
            ? std::string_view{bound.collations()[in->collation.value()].name}
            : std::string_view{"BINARY"};
    if ((prereqs & ~available) != 0U || (prereqs & self_bit) != 0U ||
        !IndexAffinityMatches(in->affinity, term_affinity) ||
        !CatalogNamesEqual(coll_name, index_term.collation_name)) {
      continue;
    }
    matches.push_back(LoopConstraintMatch{
        .constraint =
            IndexConstraintMatch{
                .kind = IndexConstraintKind::InList,
                .predicate = term.predicate,
                .conjunct_position = term.conjunct_position,
                .reject_null = true,
                .in_source =
                    PhysicalInKeySource{
                        .values = std::move(in->values),
                        .subquery = in->subquery,
                        .affinity = in->affinity,
                        .collation_name = coll_name,
                    },
            },
        .term = term_index,
        .prerequisites = prereqs,
    });
  }
  return matches;
}

}  // namespace modern_sqlite::optimizer_detail
