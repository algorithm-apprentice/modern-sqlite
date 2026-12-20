#ifndef MODERN_SQLITE_SRC_BINDER_STATEMENT_BINDER_TEMPLATES_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_BINDER_STATEMENT_BINDER_TEMPLATES_INTERNAL_HPP_

// Included at the end of statement_binder_internal.hpp to keep class declarations concise.
#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

template <typename Visitor>
inline void StatementBinder::VisitSyntaxQueryCores(Visitor&& visitor) const {
  const auto visit_query = [&](const SelectStatement& query) {
    visitor(query.first);
    for (const CompoundTerm& term : query.compounds) {
      visitor(term.core);
    }
  };
  if (const auto* root = std::get_if<SelectStatement>(&tree_.statement()); root != nullptr) {
    visit_query(*root);
  }
  for (const SelectStatement& query : tree_.select_queries()) {
    visit_query(query);
  }
}

template <typename Column>
[[nodiscard]] inline std::optional<std::size_t> StatementBinder::FindNamedSourceColumn(
    std::string_view name, std::span<const Column> columns) noexcept {
  for (std::size_t index = 0; index < columns.size(); ++index) {
    if (NamesEqual(columns[index].name, name)) {
      return index;
    }
  }
  return std::nullopt;
}

template <typename Visitor>
[[nodiscard]] inline BindExpected<void> StatementBinder::VisitUsingContributors(
    std::string_view name, SourceSpan span, std::span<const PreparedTableSource> sources,
    std::size_t begin, std::size_t end, Visitor&& visitor) const {
  for (std::size_t index = begin; index < end; ++index) {
    const auto column = FindSourceColumn(sources[index].definition, name);
    if (!column.has_value()) {
      continue;
    }
    if (!PreparedColumnIsMerged(sources[index], *column)) {
      return std::unexpected(
          BinderError(BindErrorCode::JoinConditionScope, span,
                      "ambiguous reference to " + std::string{name} + " in USING()"));
    }
    if (auto visited = visitor(PreparedColumnPosition{.source = index, .column = *column});
        !visited.has_value()) {
      return visited;
    }
  }
  return {};
}

template <typename ExpressionHeight>
[[nodiscard]] inline std::size_t StatementBinder::ComputeExpressionSyntaxHeight(
    ExpressionId id, const ExpressionHeight& expression_height) const {
  if (!syntax_normalization_.empty() &&
      syntax_normalization_[id.value].constant != ParserConstant::None) {
    return 1U;
  }
  return std::visit(
      [this, id, &expression_height](const auto& payload) -> std::size_t {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, LiteralExpression> ||
                      std::is_same_v<Payload, VariableExpression> ||
                      std::is_same_v<Payload, WildcardExpression>) {
          return 1;
        } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
          return payload.name.parts.size();
        } else if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
          return expression_height(payload.inner);
        } else if constexpr (std::is_same_v<Payload, CollateExpression>) {
          return syntax_normalization_.empty() ? expression_height(payload.operand) : 1U;
        } else if constexpr (std::is_same_v<Payload, InExpression>) {
          const auto form = syntax_normalization_.empty()
                                ? InSyntaxForm::List
                                : syntax_normalization_[id.value].membership;
          if (form == InSyntaxForm::EmptyDiscarded) {
            return 1U;
          }
          std::size_t height = expression_height(payload.operand);
          if (form == InSyntaxForm::EmptyPreserved) {
            return std::min(height + 1U, kMaximumExpressionConstructionDepth + 1U);
          }
          for (const auto value : payload.values) {
            height = std::max(height, expression_height(value) +
                                          (form == InSyntaxForm::SingletonEquality ? 1U : 0U));
          }
          return std::min(height + (payload.negated ? 2U : 1U),
                          kMaximumExpressionConstructionDepth + 1U);
        } else {
          std::size_t height = 0;
          if constexpr (std::is_same_v<Payload, UnaryExpression>) {
            height = expression_height(payload.operand);
            if (!syntax_normalization_.empty() &&
                (payload.op == UnaryOperator::Positive || payload.op == UnaryOperator::Negative) &&
                syntax_normalization_[payload.operand.value].unary_positive) {
              return height;
            }
          } else if constexpr (std::is_same_v<Payload, CastExpression> ||
                               std::is_same_v<Payload, NullTestExpression>) {
            height = expression_height(payload.operand);
          } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
            height = std::max({expression_height(payload.operand), expression_height(payload.low),
                               expression_height(payload.high)});
          } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
            if (payload.base.has_value()) {
              height = std::max(height, expression_height(*payload.base));
            }
            for (const CaseWhenClause& branch : payload.branches) {
              height = std::max(
                  {height, expression_height(branch.when), expression_height(branch.then)});
            }
            if (payload.else_expression.has_value()) {
              height = std::max(height, expression_height(*payload.else_expression));
            }
          } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
            height = std::max(expression_height(payload.left), expression_height(payload.right));
            if (payload.escape.has_value()) {
              height = std::max(height, expression_height(*payload.escape));
            }
          } else if constexpr (std::is_same_v<Payload, SubqueryExpression>) {
            height = SelectExpressionHeight(tree_.select_query(payload.query), expression_height);
          } else if constexpr (std::is_same_v<Payload, RaiseExpression>) {
            if (payload.message.has_value()) {
              height = expression_height(*payload.message);
            }
          } else {
            static_assert(std::is_same_v<Payload, FunctionCallExpression>);
            for (const ExpressionId argument : payload.arguments) {
              height = std::max(height, expression_height(argument));
            }
            if (syntax_normalization_.empty()) {
              for (const OrderingTerm& term : payload.order_by) {
                height = std::max(height, expression_height(term.expression));
              }
              if (payload.filter.has_value()) {
                height = std::max(height, expression_height(*payload.filter));
              }
            }
          }
          return std::min(height + 1U, kMaximumExpressionConstructionDepth + 1U);
        }
      },
      tree_.expression(id).payload);
}

template <typename Source>
[[nodiscard]] inline bool StatementBinder::HasInnerParenWildcardMatch(
    const Source& owner, const DecodedNameParts& qualifier) const noexcept {
  const std::span<const std::string> col_qualifiers = SourceColumnQualifiers(owner);
  if (col_qualifiers.empty()) {
    return false;
  }
  const std::span<const std::string> col_schemas = SourceColumnSchemas(owner);
  const std::span<const ParenthesizedColumnVisibility> col_vis = SourceColumnVisibility(owner);
  for (std::size_t index = 0; index < owner.source_column_count; ++index) {
    const ParenthesizedColumnVisibility vis =
        index < col_vis.size() ? col_vis[index] : ParenthesizedColumnVisibility::Both;
    if (vis == ParenthesizedColumnVisibility::UnqualifiedOnly || index >= col_qualifiers.size()) {
      continue;
    }
    if (ColumnQualifierMatches(
            col_qualifiers[index],
            index < col_schemas.size() ? std::string_view{col_schemas[index]} : std::string_view{},
            qualifier)) {
      return true;
    }
  }
  return false;
}

template <typename Source, typename IsMerged, typename Visitor>
[[nodiscard]] inline BindExpected<void> StatementBinder::VisitWildcardColumns(
    const std::optional<DecodedNameParts>& qualifier, std::span<const Source> sources,
    IsMerged&& is_merged, Visitor&& visitor) const {
  for (std::size_t owner_index = 0; owner_index < sources.size(); ++owner_index) {
    const Source& owner = sources[owner_index];
    const std::span<const std::string> col_qualifiers = SourceColumnQualifiers(owner);
    const std::span<const std::string> col_schemas = SourceColumnSchemas(owner);
    const std::span<const ParenthesizedColumnVisibility> col_vis = SourceColumnVisibility(owner);
    const bool inner_match = qualifier.has_value() && HasInnerParenWildcardMatch(owner, *qualifier);
    const bool whole_match =
        !qualifier.has_value() || (!inner_match && WildcardQualifierMatches(owner, *qualifier));
    if (!whole_match && col_qualifiers.empty()) {
      continue;
    }
    for (std::size_t index = 0; index < owner.source_column_count; ++index) {
      const ParenthesizedColumnVisibility vis =
          index < col_vis.size() ? col_vis[index] : ParenthesizedColumnVisibility::Both;
      if (!whole_match) {
        if (vis == ParenthesizedColumnVisibility::UnqualifiedOnly ||
            index >= col_qualifiers.size() ||
            !ColumnQualifierMatches(col_qualifiers[index],
                                    index < col_schemas.size()
                                        ? std::string_view{col_schemas[index]}
                                        : std::string_view{},
                                    *qualifier)) {
          continue;
        }
      } else if (vis == ParenthesizedColumnVisibility::QualifiedOnly) {
        continue;
      }
      if (!qualifier.has_value() && is_merged(owner_index, index)) {
        continue;
      }
      if (auto visited = visitor(owner_index, index); !visited.has_value()) {
        return visited;
      }
    }
  }
  return {};
}

template <typename Payload>
[[nodiscard]] inline BindExpected<BoundExpressionId> StatementBinder::BindLeafPayload(
    ExpressionId id, BindScope scope) {
  const Expression& expression = tree_.expression(id);
  const auto& payload = std::get<Payload>(expression.payload);
  if constexpr (std::is_same_v<Payload, LiteralExpression>) {
    return BindLiteral(payload, expression.span, scope);
  } else if constexpr (std::is_same_v<Payload, VariableExpression>) {
    return BindVariable(id, payload, expression.span);
  } else if constexpr (std::is_same_v<Payload, IdentifierExpression>) {
    return BindIdentifier(payload, scope);
  } else {
    static_assert(std::is_same_v<Payload, SubqueryExpression>);
    return BindSubquery(payload, expression.span, scope);
  }
}

template <typename Value>
[[nodiscard]] inline BindExpected<void> StatementBinder::RecordOrdinaryNameDiagnostic(
    BindExpected<Value> result) {
  assert(ordinary_names_ != nullptr);
  if (result.has_value()) {
    return {};
  }
  if (CurrentErrorCode() == BindErrorCode::InternalInvariant || CurrentErrorRequiresValue()) {
    return std::unexpected(result.error());
  }
  ordinary_names_->error = TakeFailure();
  return {};
}

template <typename Payload>
[[nodiscard]] inline BindExpected<BoundExpressionId> StatementBinder::AppendExpression(
    SourceSpan span, Payload payload, ExpressionProperties properties,
    ExpressionFlagSource flag_source) {
  static_assert(std::is_nothrow_move_constructible_v<Payload>);
  if constexpr (std::is_same_v<Payload, BoundScalarCallExpression> ||
                std::is_same_v<Payload, BoundCoalesceExpression> ||
                std::is_same_v<Payload, BoundConditionalExpression>) {
    impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, payload.arguments.size());
  } else if constexpr (std::is_same_v<Payload, BoundExpressionPayload>) {
    if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload); call != nullptr) {
      impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, call->arguments.size());
    } else if (const auto* coal = std::get_if<BoundCoalesceExpression>(&payload); coal != nullptr) {
      impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, coal->arguments.size());
    } else if (const auto* cond = std::get_if<BoundConditionalExpression>(&payload);
               cond != nullptr) {
      impl_->max_scalar_arg_count = std::max(impl_->max_scalar_arg_count, cond->arguments.size());
    }
  }
  const std::size_t cur_size = impl_->expressions.size();
  if (cur_size < impl_->expressions.capacity() &&
      cur_size < std::numeric_limits<std::uint32_t>::max() &&
      impl_->expression_origins.size() < impl_->expression_origins.capacity()) [[likely]] {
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
    if constexpr (std::is_same_v<Payload, BoundExpressionPayload>) {
      impl_->expressions.emplace_back_unchecked(BoundExpression{
          .span = span,
          .properties = published_properties,
          .payload = std::move(payload),
      });
    } else {
      impl_->expressions.emplace_back_unchecked(BoundExpression{
          .span = span,
          .properties = published_properties,
          .payload = BoundExpressionPayload{std::in_place_type<Payload>, std::move(payload)},
      });
    }
    impl_->expression_origins.emplace_back_unchecked();
    return BoundExpressionId{static_cast<std::uint32_t>(cur_size)};
  }
  if constexpr (std::is_same_v<Payload, BoundExpressionPayload>) {
    return AppendExpressionSlow(span, std::move(payload), properties, flag_source);
  } else {
    return AppendExpressionSlow(
        span, BoundExpressionPayload{std::in_place_type<Payload>, std::move(payload)}, properties,
        flag_source);
  }
}

template <std::size_t Size>
[[nodiscard]] inline ExpressionProperties StatementBinder::PropagatedExplicitProperties(
    const std::array<BoundExpressionId, Size>& expressions) const noexcept {
  return PropagatedExplicitProperties(
      std::span<const BoundExpressionId>{expressions.data(), expressions.size()});
}

}  // namespace modern_sqlite::binder_detail

#endif  // MODERN_SQLITE_SRC_BINDER_STATEMENT_BINDER_TEMPLATES_INTERNAL_HPP_
