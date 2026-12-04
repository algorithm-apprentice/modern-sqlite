#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

namespace {

[[nodiscard]] BindExpected<double> ParseSchemaLikelihoodProbability(const SyntaxTree& tree,
                                                                    ExpressionId id,
                                                                    SourceSpan error_span) {
  const Expression& expr = UnparenthesizedExpression(tree, id);
  const auto* literal = std::get_if<LiteralExpression>(&expr.payload);
  if (literal == nullptr ||
      (literal->kind != LiteralKind::kInteger && literal->kind != LiteralKind::kReal)) {
    return std::unexpected(
        BinderError(BindErrorCode::kInvalidLiteral, error_span,
                    "second argument to likelihood() must be a constant between 0.0 and 1.0"));
  }
  const std::string_view token = Slice(tree.source(), literal->token).value_or(Utf8View{}).bytes();
  const double parsed = internal::ParseSqliteReal(StripNumericUnderscores(token));
  if (parsed < 0.0 || parsed > 1.0) {
    return std::unexpected(
        BinderError(BindErrorCode::kInvalidLiteral, error_span,
                    "second argument to likelihood() must be a constant between 0.0 and 1.0"));
  }
  return parsed;
}

[[nodiscard]] BindExpected<void> ValidateSpecialSchemaFunctionCall(const SyntaxTree& tree,
                                                                   const FunctionCallExpression& fn,
                                                                   std::string_view fn_name,
                                                                   SourceSpan span) {
  const std::size_t argc = fn.arguments.size();
  if (NamesEqual(fn_name, "coalesce")) {
    if (argc < 2U) {
      return std::unexpected(BinderError(BindErrorCode::kWrongFunctionArity, span,
                                         "wrong number of arguments to function coalesce()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "ifnull")) {
    if (argc != 2U) {
      return std::unexpected(BinderError(BindErrorCode::kWrongFunctionArity, span,
                                         "wrong number of arguments to function ifnull()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "iif")) {
    if (argc < 2U || (argc % 2U == 0U && argc > 2U)) {
      return std::unexpected(BinderError(BindErrorCode::kWrongFunctionArity, span,
                                         "wrong number of arguments to function iif()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "likely") || NamesEqual(fn_name, "unlikely")) {
    if (argc != 1U) {
      return std::unexpected(
          BinderError(BindErrorCode::kWrongFunctionArity, span,
                      "wrong number of arguments to function " + std::string{fn_name} + "()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "likelihood")) {
    if (argc != 2U) {
      return std::unexpected(BinderError(BindErrorCode::kWrongFunctionArity, span,
                                         "wrong number of arguments to function likelihood()"));
    }
    auto prob = ParseSchemaLikelihoodProbability(tree, fn.arguments[1], span);
    if (!prob.has_value()) {
      return std::unexpected(std::move(prob.error()));
    }
    return {};
  }
  return {};
}

[[nodiscard]] bool IsUnsupportedSchemaBinaryOp(BinaryOperator op) noexcept {
  return op == BinaryOperator::kRegexp || op == BinaryOperator::kNotRegexp ||
         op == BinaryOperator::kMatch || op == BinaryOperator::kNotMatch;
}

}  // namespace

BindExpected<void> StatementBinder::ValidateCreateDefault(ExpressionId id,
                                                          std::string_view column_name) const {
  const SourceSpan root_span = tree_.expression(id).span;
  const bool parenthesized_root =
      std::holds_alternative<ParenthesizedExpression>(tree_.expression(id).payload);
  std::vector<ExpressionId> pending{id};
  while (!pending.empty()) {
    const ExpressionId current = pending.back();
    pending.pop_back();
    const Expression& expr = tree_.expression(current);
    const SourceSpan span = expr.span;
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      pending.push_back(paren->inner);
      continue;
    }
    if (const auto* literal = std::get_if<LiteralExpression>(&expr.payload); literal != nullptr) {
      auto validated = ValidateLiteralToken(*literal, true);
      if (!validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
      if (parenthesized_root && literal->kind == LiteralKind::kString) {
        const std::string_view token = SpanText(literal->token);
        if (!token.empty() && token.front() == '"') {
          return std::unexpected(BinderError(
              BindErrorCode::InvalidDefault, root_span,
              "default value of column [" + std::string{column_name} + "] is not constant"));
        }
      }
      continue;
    }
    if (const auto* identifier = std::get_if<IdentifierExpression>(&expr.payload);
        identifier != nullptr) {
      if (internal::DefaultBooleanValue(tree_, *identifier).has_value()) {
        continue;
      }
      return std::unexpected(BinderError(
          BindErrorCode::InvalidDefault, root_span,
          "default value of column [" + std::string{column_name} + "] is not constant"));
    }
    if (std::holds_alternative<VariableExpression>(expr.payload) ||
        std::holds_alternative<WildcardExpression>(expr.payload) ||
        std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return std::unexpected(BinderError(
          BindErrorCode::InvalidDefault, root_span,
          "default value of column [" + std::string{column_name} + "] is not constant"));
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      pending.push_back(unary->operand);
    } else if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload);
               binary != nullptr) {
      if (IsUnsupportedSchemaBinaryOp(binary->op)) {
        const std::string_view fn_name =
            (binary->op == BinaryOperator::kRegexp || binary->op == BinaryOperator::kNotRegexp)
                ? "regexp"
                : "match";
        return std::unexpected(NoSuchFunctionError(span, fn_name));
      }
      pending.push_back(binary->left);
      pending.push_back(binary->right);
    } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
               collate != nullptr) {
      auto name = Dequote(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      pending.push_back(collate->operand);
    } else if (const auto* cast = std::get_if<CastExpression>(&expr.payload); cast != nullptr) {
      pending.push_back(cast->operand);
    } else if (const auto* null_test = std::get_if<NullTestExpression>(&expr.payload);
               null_test != nullptr) {
      pending.push_back(null_test->operand);
    } else if (const auto* between = std::get_if<BetweenExpression>(&expr.payload);
               between != nullptr) {
      pending.push_back(between->operand);
      pending.push_back(between->low);
      pending.push_back(between->high);
    } else if (const auto* case_expr = std::get_if<CaseExpression>(&expr.payload);
               case_expr != nullptr) {
      if (case_expr->base.has_value()) {
        pending.push_back(*case_expr->base);
      }
      for (const CaseWhenClause& branch : case_expr->branches) {
        pending.push_back(branch.when);
        pending.push_back(branch.then);
      }
      if (case_expr->else_expression.has_value()) {
        pending.push_back(*case_expr->else_expression);
      }
    } else if (const auto* in_expr = std::get_if<InExpression>(&expr.payload); in_expr != nullptr) {
      pending.push_back(in_expr->operand);
      for (const ExpressionId value : in_expr->values) {
        pending.push_back(value);
      }
    } else if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() || fn->over.has_value() ||
          fn->name.parts.size() != 1U) {
        return std::unexpected(BinderError(
            BindErrorCode::InvalidDefault, span,
            "default value of column [" + std::string{column_name} + "] is not constant"));
      }
      auto fn_name = Dequote(fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      const bool is_special = NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull") ||
                              NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "likely") ||
                              NamesEqual(*fn_name, "unlikely") ||
                              NamesEqual(*fn_name, "likelihood");
      if (is_special) {
        if (auto ok = ValidateSpecialSchemaFunctionCall(tree_, *fn, *fn_name, span);
            !ok.has_value()) {
          return ok;
        }
      } else {
        const bool is_agg = AggregateFunctionNameExists(*fn_name);
        const bool is_scalar = FunctionNameExists(*fn_name);
        if (is_agg && !is_scalar) {
          return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, span,
                                             "misuse of aggregate function " + *fn_name + "()"));
        }
        if (is_scalar &&
            !environment_.functions().Resolve(*fn_name, fn->arguments.size()).has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::kWrongFunctionArity, span,
                          "wrong number of arguments to function " + *fn_name + "()"));
        }
      }
      for (const ExpressionId arg : fn->arguments) {
        pending.push_back(arg);
      }
    } else {
      return std::unexpected(BinderError(
          BindErrorCode::InvalidDefault, span,
          "default value of column [" + std::string{column_name} + "] is not constant"));
    }
  }
  return {};
}

BindExpected<void> StatementBinder::ValidateCreateCheckExpression(
    ExpressionId root, std::span<const std::string> column_names) const {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId current = pending.back();
    pending.pop_back();
    const Expression& expr = tree_.expression(current);
    const SourceSpan span = expr.span;
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      pending.push_back(paren->inner);
      continue;
    }
    if (const auto* literal = std::get_if<LiteralExpression>(&expr.payload); literal != nullptr) {
      auto validated = ValidateLiteralToken(*literal, false);
      if (!validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
      continue;
    }
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kInvalidInput, span,
                                         "parameters prohibited in CHECK constraints"));
    }
    if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kInvalidInput, span,
                                         "subqueries prohibited in CHECK constraints"));
    }
    if (std::holds_alternative<WildcardExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kInvalidInput, span,
                                         "wildcard prohibited in CHECK constraints"));
    }
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      if (ident->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::kNoSuchColumn, span,
                                           "qualified column prohibited in CHECK"));
      }
      auto col_name = Dequote(ident->name.parts.front());
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      const bool exists =
          std::ranges::any_of(column_names,
                              [&](const std::string& col) { return NamesEqual(col, *col_name); }) ||
          IsRowIdName(*col_name);
      if (!exists) {
        return std::unexpected(
            BinderError(BindErrorCode::kNoSuchColumn, span, "no such column: " + *col_name));
      }
      continue;
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      pending.push_back(unary->operand);
    } else if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload);
               binary != nullptr) {
      if (IsUnsupportedSchemaBinaryOp(binary->op)) {
        const std::string_view fn_name =
            (binary->op == BinaryOperator::kRegexp || binary->op == BinaryOperator::kNotRegexp)
                ? "regexp"
                : "match";
        return std::unexpected(NoSuchFunctionError(span, fn_name));
      }
      pending.push_back(binary->left);
      pending.push_back(binary->right);
    } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
               collate != nullptr) {
      auto name = Dequote(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      pending.push_back(collate->operand);
    } else if (const auto* cast = std::get_if<CastExpression>(&expr.payload); cast != nullptr) {
      pending.push_back(cast->operand);
    } else if (const auto* null_test = std::get_if<NullTestExpression>(&expr.payload);
               null_test != nullptr) {
      pending.push_back(null_test->operand);
    } else if (const auto* between = std::get_if<BetweenExpression>(&expr.payload);
               between != nullptr) {
      pending.push_back(between->operand);
      pending.push_back(between->low);
      pending.push_back(between->high);
    } else if (const auto* case_expr = std::get_if<CaseExpression>(&expr.payload);
               case_expr != nullptr) {
      if (case_expr->base.has_value()) {
        pending.push_back(*case_expr->base);
      }
      for (const CaseWhenClause& branch : case_expr->branches) {
        pending.push_back(branch.when);
        pending.push_back(branch.then);
      }
      if (case_expr->else_expression.has_value()) {
        pending.push_back(*case_expr->else_expression);
      }
    } else if (const auto* in_expr = std::get_if<InExpression>(&expr.payload); in_expr != nullptr) {
      pending.push_back(in_expr->operand);
      for (const ExpressionId value : in_expr->values) {
        pending.push_back(value);
      }
    } else if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() || fn->over.has_value() ||
          fn->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::kInvalidInput, span,
                                           "invalid function call in CHECK constraint"));
      }
      auto fn_name = Dequote(fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      const bool is_special = NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull") ||
                              NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "likely") ||
                              NamesEqual(*fn_name, "unlikely") ||
                              NamesEqual(*fn_name, "likelihood");
      if (is_special) {
        if (auto ok = ValidateSpecialSchemaFunctionCall(tree_, *fn, *fn_name, span);
            !ok.has_value()) {
          return ok;
        }
      } else {
        const bool is_agg = AggregateFunctionNameExists(*fn_name);
        const bool is_scalar = FunctionNameExists(*fn_name);
        if (is_agg && !is_scalar) {
          return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, span,
                                             "misuse of aggregate function " + *fn_name + "()"));
        }
        if (!is_scalar) {
          return std::unexpected(NoSuchFunctionError(span, *fn_name));
        }
        if (!environment_.functions().Resolve(*fn_name, fn->arguments.size()).has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::kWrongFunctionArity, span,
                          "wrong number of arguments to function " + *fn_name + "()"));
        }
      }
      for (const ExpressionId arg : fn->arguments) {
        pending.push_back(arg);
      }
    }
  }
  return {};
}

BindExpected<BoundExpressionId> StatementBinder::BindSchemaExpression(
    const SyntaxTree& schema_tree, ExpressionId root, SourceSpan owner_span,
    const BoundMutationTarget* target, bool allow_columns, std::vector<bool>* references_column,
    bool* references_rowid) {
  const auto span_text = [&](SourceSpan span) -> std::string_view {
    return SpanText(schema_tree, span);
  };
  const auto dequote_schema = [&](SourceSpan span) -> BindExpected<std::string> {
    auto decoded = internal::DequoteSqlToken(span_text(span));
    if (!decoded.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInvalidLiteral, owner_span,
                                         "unterminated quoted schema token"));
    }
    return std::move(*decoded);
  };
  const auto resolve_schema_column =
      [&](std::string_view name) -> BindExpected<std::optional<BoundExpressionId>> {
    if (!allow_columns || target == nullptr) {
      return std::optional<BoundExpressionId>{};
    }
    for (std::size_t col_idx = 0; col_idx < target->columns.size(); ++col_idx) {
      if (NamesEqual(target->columns[col_idx].name, name)) {
        if (references_column != nullptr && col_idx < references_column->size()) {
          (*references_column)[col_idx] = true;
        }
        const BoundSourceColumnId col_id{
            static_cast<std::uint32_t>(target->check_source_column_begin + col_idx)};
        const CatalogColumn& catalog_col = catalog_->column(target->table, ColumnId{col_idx});
        auto collation = InternCollation(catalog_col.collation_name, owner_span);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        ExpressionProperties props;
        props.affinity = target->columns[col_idx].affinity;
        props.collation = *collation;
        auto expr = AppendExpression(owner_span, BoundColumnExpression{.column = col_id}, props,
                                     ExpressionFlagSource::ExplicitProperties);
        if (!expr.has_value()) {
          return std::unexpected(std::move(expr.error()));
        }
        return std::optional<BoundExpressionId>{*expr};
      }
    }
    if (IsRowIdName(name) && target->check_source_id.has_value()) {
      if (references_rowid != nullptr) {
        *references_rowid = true;
      }
      if (target->rowid_alias.has_value() && references_column != nullptr &&
          target->rowid_alias->value < references_column->size()) {
        (*references_column)[target->rowid_alias->value] = true;
      }
      ExpressionProperties props;
      props.affinity = TypeAffinity::kInteger;
      auto expr =
          AppendExpression(owner_span, BoundRowIdExpression{.source = *target->check_source_id},
                           props, ExpressionFlagSource::ExplicitProperties);
      if (!expr.has_value()) {
        return std::unexpected(std::move(expr.error()));
      }
      return std::optional<BoundExpressionId>{*expr};
    }
    return std::optional<BoundExpressionId>{};
  };

  const auto bind_rec = [&](auto&& self, ExpressionId id,
                            std::size_t depth) -> BindExpected<BoundExpressionId> {
    if (depth > kMaximumExpressionConstructionDepth) {
      return std::unexpected(BinderError(BindErrorCode::kExpressionDepthExceeded, owner_span,
                                         "schema expression depth exceeded"));
    }
    const Expression& expr = schema_tree.expression(id);
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      return self(self, paren->inner, depth + 1U);
    }
    if (const auto* literal = std::get_if<LiteralExpression>(&expr.payload); literal != nullptr) {
      if (literal->kind == LiteralKind::kCurrentDate ||
          literal->kind == LiteralKind::kCurrentTime ||
          literal->kind == LiteralKind::kCurrentTimestamp) {
        ExpressionProperties props;
        props.has_function_flag = true;
        return AppendExpression(owner_span, BoundCurrentTimeExpression{.kind = literal->kind},
                                props, ExpressionFlagSource::ExplicitProperties);
      }
      const std::string_view token = span_text(literal->token);
      if (literal->kind == LiteralKind::kTrue || literal->kind == LiteralKind::kFalse) {
        auto col = resolve_schema_column(token);
        if (!col.has_value()) {
          return std::unexpected(std::move(col.error()));
        }
        if (col->has_value()) {
          return **col;
        }
        return AppendBooleanConstant(literal->kind == LiteralKind::kTrue, owner_span, std::nullopt);
      }
      if (literal->kind == LiteralKind::kString && !token.empty() && token.front() == '"') {
        auto decoded = dequote_schema(literal->token);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        auto col = resolve_schema_column(*decoded);
        if (!col.has_value()) {
          return std::unexpected(std::move(col.error()));
        }
        if (col->has_value()) {
          return **col;
        }
        if (!options_.enable_double_quoted_strings && allow_columns) {
          return std::unexpected(
              BinderError(BindErrorCode::kNoSuchColumn, owner_span, "no such column: " + *decoded));
        }
        return AppendExpression(
            owner_span, BoundLiteralExpression{.value = SqlValue::Text(std::move(*decoded))}, {},
            ExpressionFlagSource::ExplicitProperties);
      }
      if (!allow_columns && literal->kind == LiteralKind::kString && !IsQuotedToken(token)) {
        return AppendExpression(owner_span,
                                BoundLiteralExpression{.value = SqlValue::Text(std::string{token})},
                                {}, ExpressionFlagSource::ExplicitProperties);
      }
      auto value = MaterializeLiteralValue(literal->kind, token, owner_span);
      if (!value.has_value()) {
        return std::unexpected(std::move(value.error()));
      }
      // Do not set numeric_token_kind because schema_tree spans do not index the DML source.
      return AppendExpression(owner_span, BoundLiteralExpression{.value = std::move(*value)}, {},
                              ExpressionFlagSource::ExplicitProperties);
    }
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      if (!allow_columns) {
        if (const auto boolean = internal::DefaultBooleanValue(schema_tree, *ident);
            boolean.has_value()) {
          return AppendBooleanConstant(*boolean, owner_span, std::nullopt);
        }
        return std::unexpected(BinderError(BindErrorCode::InvalidDefault, owner_span,
                                           "default value is not constant"));
      }
      if (ident->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::kNoSuchColumn, owner_span,
                                           "qualified column prohibited in CHECK"));
      }
      auto col_name = dequote_schema(ident->name.parts.front());
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      auto resolved = resolve_schema_column(*col_name);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      if (!resolved->has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::kNoSuchColumn, owner_span, "no such column: " + *col_name));
      }
      return **resolved;
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      if (unary->op == UnaryOperator::kNegative) {
        if (const LiteralExpression* lit =
                internal::UnaryNumericLiteral(schema_tree, unary->operand);
            lit != nullptr &&
            (lit->kind == LiteralKind::kInteger || lit->kind == LiteralKind::kReal)) {
          auto val = MaterializeLiteralValue(lit->kind, span_text(lit->token), owner_span, true);
          if (!val.has_value()) {
            return std::unexpected(std::move(val.error()));
          }
          return AppendExpression(owner_span, BoundLiteralExpression{.value = std::move(*val)}, {},
                                  ExpressionFlagSource::ExplicitProperties);
        }
      }
      auto operand = self(self, unary->operand, depth + 1U);
      if (!operand.has_value()) {
        return std::unexpected(std::move(operand.error()));
      }
      BoundUnaryOperation op = BoundUnaryOperation::kPositive;
      switch (unary->op) {
        case UnaryOperator::kPositive:
          op = BoundUnaryOperation::kPositive;
          break;
        case UnaryOperator::kNegative:
          op = BoundUnaryOperation::kNegative;
          break;
        case UnaryOperator::kBitwiseNot:
          op = BoundUnaryOperation::kBitwiseNot;
          break;
        case UnaryOperator::kNot:
          op = BoundUnaryOperation::kLogicalNot;
          break;
      }
      return AppendBoundUnary(op, *operand, owner_span, ConstructionProperties{});
    }
    if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload); binary != nullptr) {
      if (IsUnsupportedSchemaBinaryOp(binary->op)) {
        const std::string_view fn_name =
            (binary->op == BinaryOperator::kRegexp || binary->op == BinaryOperator::kNotRegexp)
                ? "regexp"
                : "match";
        return NoSuchFunction(owner_span, fn_name);
      }
      auto left = self(self, binary->left, depth + 1U);
      if (!left.has_value()) {
        return std::unexpected(std::move(left.error()));
      }
      auto right = self(self, binary->right, depth + 1U);
      if (!right.has_value()) {
        return std::unexpected(std::move(right.error()));
      }
      if (binary->op == BinaryOperator::kLike || binary->op == BinaryOperator::kNotLike ||
          binary->op == BinaryOperator::kGlob || binary->op == BinaryOperator::kNotGlob) {
        const bool is_glob =
            binary->op == BinaryOperator::kGlob || binary->op == BinaryOperator::kNotGlob;
        const bool negated =
            binary->op == BinaryOperator::kNotLike || binary->op == BinaryOperator::kNotGlob;
        auto resolved = environment_.functions().Resolve(is_glob ? "glob" : "like", 2U);
        if (!resolved.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::kNoSuchFunction, owner_span,
                                             std::string{resolved.error().message()}));
        }
        auto fn_id = InternFunction(**resolved, owner_span);
        if (!fn_id.has_value()) {
          return std::unexpected(std::move(fn_id.error()));
        }
        auto coll = InternCollation("BINARY", owner_span);
        if (!coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
        auto call = AppendExpression(owner_span,
                                     BoundScalarCallExpression{
                                         .function = *fn_id,
                                         .collation = *coll,
                                         .arguments = {*right, *left},
                                     },
                                     PropagatedExplicitProperties(std::array{*left, *right}),
                                     ExpressionFlagSource::ExplicitProperties);
        if (!call.has_value() || !negated) {
          return call;
        }
        return AppendBoundUnary(BoundUnaryOperation::kLogicalNot, *call, owner_span,
                                ConstructionProperties{});
      }
      if (binary->op == BinaryOperator::kIs || binary->op == BinaryOperator::kIsNot) {
        if (const std::optional<bool> truth = TruthLiteral(*right); truth.has_value()) {
          return AppendExpression(
              owner_span,
              BoundTruthTestExpression{
                  .operand = *left,
                  .expected = *truth ? BoundTruthValue::kTrue : BoundTruthValue::kFalse,
                  .negated = binary->op == BinaryOperator::kIsNot,
              },
              PropagatedExplicitProperties(std::array{*left, *right}),
              ExpressionFlagSource::ExplicitProperties);
        }
        if (IsDirectNullLiteral(*right)) {
          auto coll = InternCollation("BINARY", owner_span);
          if (!coll.has_value()) {
            return std::unexpected(std::move(coll.error()));
          }
          return AppendExpression(owner_span,
                                  BoundComparisonExpression{
                                      .comparison = ToSqlComparison(binary->op),
                                      .affinity = TypeAffinity::kNone,
                                      .collation = *coll,
                                      .left = *left,
                                      .right = *right,
                                  },
                                  PropagatedExplicitProperties(std::array{*left, *right}),
                                  ExpressionFlagSource::ExplicitProperties);
        }
      }
      if (IsComparisonOperation(binary->op)) {
        return AppendBoundComparison(ToSqlComparison(binary->op), *left, *right, owner_span,
                                     ConstructionProperties{});
      }
      return AppendBoundBinary(ToBoundBinary(binary->op), *left, *right, owner_span,
                               ConstructionProperties{});
    }
    if (const auto* collate = std::get_if<CollateExpression>(&expr.payload); collate != nullptr) {
      auto operand = self(self, collate->operand, depth + 1U);
      if (!operand.has_value()) {
        return std::unexpected(std::move(operand.error()));
      }
      auto name = dequote_schema(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      auto coll = InternCollation(*name, owner_span);
      if (!coll.has_value()) {
        return std::unexpected(std::move(coll.error()));
      }
      ExpressionProperties props = Properties(*operand);
      props.collation = *coll;
      props.explicit_collation = true;
      return AppendExpression(owner_span,
                              BoundCollateExpression{.operand = *operand, .collation = *coll},
                              props, ExpressionFlagSource::ExplicitProperties);
    }
    if (const auto* cast = std::get_if<CastExpression>(&expr.payload); cast != nullptr) {
      auto operand = self(self, cast->operand, depth + 1U);
      if (!operand.has_value()) {
        return std::unexpected(std::move(operand.error()));
      }
      const TypeAffinity affinity = DetermineTypeAffinity(span_text(cast->type_name));
      CastTarget cast_target = CastTarget::kNumeric;
      switch (affinity) {
        case TypeAffinity::kInteger:
          cast_target = CastTarget::kInteger;
          break;
        case TypeAffinity::kReal:
          cast_target = CastTarget::kReal;
          break;
        case TypeAffinity::kText:
          cast_target = CastTarget::kText;
          break;
        case TypeAffinity::kBlob:
        case TypeAffinity::kNone:
          cast_target = CastTarget::kBlob;
          break;
        case TypeAffinity::kNumeric:
          cast_target = CastTarget::kNumeric;
          break;
      }
      const ExpressionProperties operand_props = Properties(*operand);
      ExpressionProperties props = PropagatedExplicitProperties(std::array{*operand});
      props.affinity = affinity;
      props.collation = operand_props.collation;
      props.explicit_collation = operand_props.explicit_collation;
      return AppendExpression(owner_span,
                              BoundCastExpression{.operand = *operand, .target = cast_target},
                              props, ExpressionFlagSource::ExplicitProperties);
    }
    if (const auto* null_test = std::get_if<NullTestExpression>(&expr.payload);
        null_test != nullptr) {
      auto operand = self(self, null_test->operand, depth + 1U);
      if (!operand.has_value()) {
        return std::unexpected(std::move(operand.error()));
      }
      auto null_lit = AppendExpression(owner_span, BoundLiteralExpression{.value = SqlValue{}}, {},
                                       ExpressionFlagSource::ExplicitProperties);
      if (!null_lit.has_value()) {
        return std::unexpected(std::move(null_lit.error()));
      }
      auto coll = InternCollation("BINARY", owner_span);
      if (!coll.has_value()) {
        return std::unexpected(std::move(coll.error()));
      }
      return AppendExpression(
          owner_span,
          BoundComparisonExpression{
              .comparison = null_test->negated ? SqlComparison::kIsNot : SqlComparison::kIs,
              .affinity = TypeAffinity::kNone,
              .collation = *coll,
              .left = *operand,
              .right = *null_lit,
          },
          PropagatedExplicitProperties(std::array{*operand, *null_lit}),
          ExpressionFlagSource::ExplicitProperties);
    }
    if (const auto* between = std::get_if<BetweenExpression>(&expr.payload); between != nullptr) {
      auto operand = self(self, between->operand, depth + 1U);
      if (!operand.has_value()) {
        return std::unexpected(std::move(operand.error()));
      }
      auto low = self(self, between->low, depth + 1U);
      if (!low.has_value()) {
        return std::unexpected(std::move(low.error()));
      }
      auto high = self(self, between->high, depth + 1U);
      if (!high.has_value()) {
        return std::unexpected(std::move(high.error()));
      }
      auto low_collation = SelectComparisonCollation(std::array{*operand, *low}, owner_span);
      if (!low_collation.has_value()) {
        return std::unexpected(std::move(low_collation.error()));
      }
      auto high_collation = SelectComparisonCollation(std::array{*operand, *high}, owner_span);
      if (!high_collation.has_value()) {
        return std::unexpected(std::move(high_collation.error()));
      }
      return AppendExpression(owner_span,
                              BoundBetweenExpression{
                                  .operand = *operand,
                                  .low = *low,
                                  .high = *high,
                                  .low_affinity = SelectComparisonAffinity(
                                      Properties(*operand).affinity, Properties(*low).affinity),
                                  .low_collation = *low_collation,
                                  .high_affinity = SelectComparisonAffinity(
                                      Properties(*operand).affinity, Properties(*high).affinity),
                                  .high_collation = *high_collation,
                                  .negated = between->negated,
                              },
                              PropagatedExplicitProperties(std::array{*operand, *low, *high}),
                              ExpressionFlagSource::ExplicitProperties);
    }
    if (const auto* case_expr = std::get_if<CaseExpression>(&expr.payload); case_expr != nullptr) {
      std::vector<BoundExpressionId> children;
      const std::size_t count = (case_expr->base.has_value() ? 1U : 0U) +
                                case_expr->branches.size() * 2U +
                                (case_expr->else_expression.has_value() ? 1U : 0U);
      children.reserve(count);
      if (case_expr->base.has_value()) {
        auto b = self(self, *case_expr->base, depth + 1U);
        if (!b.has_value()) {
          return std::unexpected(std::move(b.error()));
        }
        children.push_back(*b);
      }
      for (const CaseWhenClause& branch : case_expr->branches) {
        auto w = self(self, branch.when, depth + 1U);
        if (!w.has_value()) {
          return std::unexpected(std::move(w.error()));
        }
        auto t = self(self, branch.then, depth + 1U);
        if (!t.has_value()) {
          return std::unexpected(std::move(t.error()));
        }
        children.push_back(*w);
        children.push_back(*t);
      }
      if (case_expr->else_expression.has_value()) {
        auto e = self(self, *case_expr->else_expression, depth + 1U);
        if (!e.has_value()) {
          return std::unexpected(std::move(e.error()));
        }
        children.push_back(*e);
      }
      const ExpressionProperties props = PropagatedExplicitProperties(children);
      if (!case_expr->base.has_value()) {
        return AppendExpression(owner_span,
                                BoundConditionalExpression{.arguments = std::move(children)}, props,
                                ExpressionFlagSource::ExplicitProperties);
      }
      const BoundExpressionId base = children.front();
      std::vector<BoundCaseBranch> branches;
      branches.reserve(case_expr->branches.size());
      for (std::size_t idx = 0; idx < case_expr->branches.size(); ++idx) {
        const BoundExpressionId when = children[1U + idx * 2U];
        const BoundExpressionId then = children[1U + idx * 2U + 1U];
        auto coll = SelectComparisonCollation(std::array{base, when}, owner_span);
        if (!coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
        branches.push_back(BoundCaseBranch{
            .when = when,
            .then = then,
            .affinity =
                SelectComparisonAffinity(Properties(base).affinity, Properties(when).affinity),
            .collation = *coll,
        });
      }
      std::optional<BoundExpressionId> else_expr;
      if (case_expr->else_expression.has_value()) {
        else_expr = children.back();
      }
      return AppendExpression(owner_span,
                              BoundCaseExpression{
                                  .base = base,
                                  .branches = std::move(branches),
                                  .else_expression = else_expr,
                              },
                              props, ExpressionFlagSource::ExplicitProperties);
    }
    if (const auto* in_expr = std::get_if<InExpression>(&expr.payload); in_expr != nullptr) {
      auto operand = self(self, in_expr->operand, depth + 1U);
      if (!operand.has_value()) {
        return std::unexpected(std::move(operand.error()));
      }
      std::vector<BoundExpressionId> vals;
      vals.reserve(in_expr->values.size());
      for (const ExpressionId val_id : in_expr->values) {
        auto v = self(self, val_id, depth + 1U);
        if (!v.has_value()) {
          return std::unexpected(std::move(v.error()));
        }
        vals.push_back(*v);
      }
      const InSyntaxForm form = vals.empty() ? InSyntaxForm::EmptyPreserved : InSyntaxForm::List;
      return FinishInBinding(*in_expr, owner_span, form, *operand, std::move(vals));
    }
    if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() || fn->over.has_value() ||
          fn->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::kInvalidInput, owner_span,
                                           "unsupported function in schema expr"));
      }
      auto fn_name = dequote_schema(fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      if (NamesEqual(*fn_name, "likelihood")) {
        if (fn->arguments.size() != 2U) {
          return WrongArity(owner_span, *fn_name);
        }
        auto prob = ParseSchemaLikelihoodProbability(schema_tree, fn->arguments[1], owner_span);
        if (!prob.has_value()) {
          return std::unexpected(std::move(prob.error()));
        }
        auto arg0 = self(self, fn->arguments[0], depth + 1U);
        if (!arg0.has_value()) {
          return std::unexpected(std::move(arg0.error()));
        }
        ExpressionProperties props = PropagatedExplicitProperties(std::array{*arg0});
        props.has_function_flag = true;
        return AppendExpression(owner_span,
                                BoundLikelihoodExpression{
                                    .operand = *arg0,
                                    .probability = *prob,
                                },
                                props, ExpressionFlagSource::ExplicitProperties);
      }
      std::vector<BoundExpressionId> args;
      args.reserve(fn->arguments.size());
      for (const ExpressionId arg_id : fn->arguments) {
        auto a = self(self, arg_id, depth + 1U);
        if (!a.has_value()) {
          return std::unexpected(std::move(a.error()));
        }
        args.push_back(*a);
      }
      ExpressionProperties props = PropagatedExplicitProperties(args);
      props.has_function_flag = true;
      if (NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull")) {
        const bool is_ifnull = NamesEqual(*fn_name, "ifnull");
        if ((is_ifnull && args.size() != 2U) || (!is_ifnull && args.size() < 2U)) {
          return WrongArity(owner_span, *fn_name);
        }
        return AppendExpression(owner_span, BoundCoalesceExpression{.arguments = std::move(args)},
                                props, ExpressionFlagSource::ExplicitProperties);
      }
      if (NamesEqual(*fn_name, "iif")) {
        if (args.size() < 2U || (args.size() % 2U == 0U && args.size() > 2U)) {
          return WrongArity(owner_span, *fn_name);
        }
        return AppendExpression(owner_span,
                                BoundConditionalExpression{.arguments = std::move(args)}, props,
                                ExpressionFlagSource::ExplicitProperties);
      }
      if (NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely")) {
        if (args.size() != 1U) {
          return WrongArity(owner_span, *fn_name);
        }
        return AppendExpression(owner_span,
                                BoundLikelihoodExpression{
                                    .operand = args.front(),
                                    .probability = NamesEqual(*fn_name, "likely") ? 0.9375 : 0.0625,
                                },
                                props, ExpressionFlagSource::ExplicitProperties);
      }
      auto resolved = environment_.functions().Resolve(*fn_name, args.size());
      if (!resolved.has_value()) {
        if (FunctionNameExists(*fn_name)) {
          return WrongArity(owner_span, *fn_name);
        }
        return NoSuchFunction(owner_span, *fn_name);
      }
      auto fn_id = InternFunction(**resolved, owner_span);
      if (!fn_id.has_value()) {
        return std::unexpected(std::move(fn_id.error()));
      }
      auto coll = (**resolved).uses_collation() ? SelectFunctionCollation(args, owner_span)
                                                : InternCollation("BINARY", owner_span);
      if (!coll.has_value()) {
        return std::unexpected(std::move(coll.error()));
      }
      return AppendExpression(owner_span,
                              BoundScalarCallExpression{
                                  .function = *fn_id,
                                  .collation = *coll,
                                  .arguments = std::move(args),
                              },
                              props, ExpressionFlagSource::ExplicitProperties);
    }
    return std::unexpected(
        BinderError(BindErrorCode::kInvalidInput, owner_span, "unsupported schema expression"));
  };
  return bind_rec(bind_rec, root, 0U);
}

BindExpected<void> StatementBinder::BindTargetCheckConstraints(BoundMutationTarget& target,
                                                               bool publish_source) {
  const CatalogTable& catalog_table = catalog_->table(target.table);
  if (catalog_table.check_constraints.empty()) {
    return {};
  }
  if (publish_source) {
    auto id = AllocateSourceId(target.span);
    if (!id.has_value()) {
      return std::unexpected(std::move(id.error()));
    }
    target.check_source_id = *id;
    target.check_source_column_begin = impl_->source_columns.size();
    impl_->source_columns.reserve(impl_->source_columns.size() + target.columns.size());
    for (const BoundMutationColumn& col : target.columns) {
      impl_->source_columns.push_back(BoundSourceColumn{
          .source = *id,
          .rowid_alias = target.rowid_alias == col.column,
          .name = col.name,
          .declared_type = col.declared_type,
          .affinity = col.affinity,
          .collation_name = catalog_->column(target.table, col.column).collation_name,
          .catalog_column = col.column,
      });
    }
  }
  target.check_constraints.reserve(catalog_table.check_constraints.size());
  for (const SchemaExpression& check_expr : catalog_table.check_constraints) {
    std::vector<bool> refs_col(target.columns.size(), false);
    bool refs_rowid = false;
    auto bound =
        BindSchemaExpression(catalog_->definition(check_expr.definition), check_expr.expression,
                             target.span, &target, true, &refs_col, &refs_rowid);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    target.check_constraints.push_back(BoundCheckConstraint{
        .expression = *bound,
        .references_column = std::move(refs_col),
        .references_rowid = refs_rowid,
    });
  }
  return {};
}

BindExpected<void> StatementBinder::BindUpdateNotNullDefaults(BoundUpdate::Impl& update) {
  for (BoundMutationColumn& column : update.target.columns) {
    if (column.rowid_alias || !column.not_null || !column.has_default) {
      continue;
    }
    const ConflictAction effective =
        update.conflict != ConflictAction::kDefault ? update.conflict : column.not_null_conflict;
    if (effective != ConflictAction::kReplace) {
      continue;
    }
    const bool updated =
        std::ranges::any_of(update.assignments, [&](const BoundUpdateAssignment& assignment) {
          return assignment.effective && assignment.target.column == column.column;
        });
    if (!updated) {
      continue;
    }
    const CatalogColumn& catalog_col = catalog_->column(update.target.table, column.column);
    if (!catalog_col.default_expression.has_value()) {
      continue;
    }
    if (catalog_col.missing_record_value != nullptr) {
      auto materialized = MaterializeConstantDefault(
          catalog_->definition(catalog_col.default_expression->definition),
          catalog_col.default_expression->expression, column.affinity,
          ConstantSyntaxOrigin::Schema);
      if (materialized.has_value()) {
        column.default_value = std::move(*materialized);
        continue;
      }
    }
    auto bound = BindSchemaExpression(
        catalog_->definition(catalog_col.default_expression->definition),
        catalog_col.default_expression->expression, update.target.span, nullptr, false);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    column.default_expression = *bound;
  }
  return {};
}

BindExpected<void> StatementBinder::MaterializeInsertDefaults(BoundInsert::Impl& insert) {
  std::vector<bool> supplied(insert.explicit_columns ? insert.target.columns.size() : 0U, false);
  if (insert.explicit_columns) {
    for (const BoundInsertValue& value : insert.values) {
      if (value.target.column.has_value()) {
        supplied[value.target.column->value] = true;
      }
    }
    for (const BoundInsertTargetField& field : insert.target_fields) {
      if (field.target.column.has_value()) {
        supplied[field.target.column->value] = true;
      }
    }
  }
  std::optional<BindError> value_error;
  for (BoundMutationColumn& column : insert.target.columns) {
    if (column.rowid_alias) {
      continue;
    }
    const ConflictAction effective_nn =
        insert.conflict != ConflictAction::kDefault ? insert.conflict : column.not_null_conflict;
    const bool needed_for_replace =
        column.not_null && column.has_default && effective_nn == ConflictAction::kReplace;
    const bool omitted =
        insert.default_values || (insert.explicit_columns && !supplied[column.column.value]);
    column.omitted_in_insert = omitted;
    if (!omitted && !needed_for_replace) {
      continue;
    }
    const CatalogColumn& catalog_col = catalog_->column(insert.target.table, column.column);
    const auto& expression = catalog_col.default_expression;
    if (!expression.has_value()) {
      continue;
    }
    if (catalog_col.missing_record_value != nullptr) {
      auto materialized = MaterializeConstantDefault(catalog_->definition(expression->definition),
                                                     expression->expression, column.affinity,
                                                     ConstantSyntaxOrigin::Schema);
      if (!materialized.has_value()) {
        BindError error = std::move(materialized.error());
        error.span = insert.target.span;
        if (!error.value_requirement) {
          return std::unexpected(std::move(error));
        }
        value_error = std::move(error);
        continue;
      }
      column.default_value = std::move(*materialized);
      continue;
    }
    auto bound = BindSchemaExpression(catalog_->definition(expression->definition),
                                      expression->expression, insert.target.span, nullptr, false);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    column.default_expression = *bound;
  }
  if (value_error.has_value()) {
    return std::unexpected(std::move(*value_error));
  }
  return {};
}

BindExpected<SqlValue> StatementBinder::MaterializeSyntaxConstant(const SyntaxTree& tree,
                                                                  ExpressionId id,
                                                                  ConstantSyntaxOrigin origin) {
  compiler_detail::ContinuationStack<ExpressionId> negations;
  std::optional<SqlValue> signed_literal;
  while (true) {
    const auto& payload = tree.expression(id).payload;
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
      continue;
    }
    const auto* unary = std::get_if<UnaryExpression>(&payload);
    if (unary == nullptr ||
        (unary->op != UnaryOperator::kPositive && unary->op != UnaryOperator::kNegative)) {
      break;
    }
    if (unary->op == UnaryOperator::kNegative) {
      const auto* literal = internal::UnaryNumericLiteral(tree, unary->operand);
      if (literal != nullptr &&
          (literal->kind == LiteralKind::kInteger || literal->kind == LiteralKind::kReal)) {
        if (auto validated = ValidateLiteralToken(tree, *literal, true); !validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        auto materialized = MaterializeBoundLiteral(
            {.kind = literal->kind, .token = Utf8View{SpanText(tree, literal->token)}},
            literal->token, true);
        if (!materialized.has_value()) {
          return std::unexpected(std::move(materialized.error()));
        }
        signed_literal.emplace(std::move(*materialized));
        break;
      }
      negations.Push(ExpressionId{id});
    }
    id = unary->operand;
  }
  BindExpected<SqlValue> value = signed_literal.has_value()
                                     ? std::move(*signed_literal)
                                     : MaterializeSyntaxConstantLeaf(tree, id, origin);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  if (!negations.empty()) {
    const SqlValue zero = SqlValue::Integer(0);
    while (!negations.empty()) {
      static_cast<void>(negations.Pop());
      SqlValue result;
      SqlValueAccess::Subtract(result, zero, *value);
      value = std::move(result);
    }
  }
  return value;
}

BindExpected<SqlValue> StatementBinder::MaterializeSyntaxConstantLeaf(const SyntaxTree& tree,
                                                                      ExpressionId id,
                                                                      ConstantSyntaxOrigin origin) {
  const Expression& expression = tree.expression(id);
  if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      literal != nullptr) {
    const std::string_view token = SpanText(tree, literal->token);
    if (origin == ConstantSyntaxOrigin::Schema && literal->kind == LiteralKind::kNull &&
        IsExactlyTokenKind(token, TokenKind::kVariable)) {
      return SqlValue{};
    }
    BindExpected<void> validated = ValidateLiteralToken(tree, *literal, true);
    if (!validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
    if (literal->kind == LiteralKind::kCurrentDate || literal->kind == LiteralKind::kCurrentTime ||
        literal->kind == LiteralKind::kCurrentTimestamp) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expression.span,
                                         "current-time defaults are not supported"));
    }
    return MaterializeLiteralValue(literal->kind, token, literal->token);
  }
  if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      identifier != nullptr) {
    if (const auto boolean = internal::DefaultBooleanValue(tree, *identifier);
        boolean.has_value()) {
      return SqlValue::Integer(*boolean ? 1 : 0);
    }
  }
  return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expression.span,
                                     "default value must be a constant literal"));
}

BindExpected<std::shared_ptr<const SqlValue>> StatementBinder::MaterializeConstantDefault(
    const SyntaxTree& tree, ExpressionId id, TypeAffinity affinity, ConstantSyntaxOrigin origin) {
  BindExpected<SqlValue> value = MaterializeSyntaxConstant(tree, id, origin);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  return std::make_shared<const SqlValue>(ApplyAffinity(std::move(*value), affinity));
}

BindExpected<std::vector<std::string>> StatementBinder::PrepareViewColumns(ViewId view_id,
                                                                           SourceSpan span) {
  const CatalogView& view = catalog_->view(view_id);
  if (std::ranges::find(*active_views_, view_id) != active_views_->end()) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                       "view " + view.name + " is circularly defined"));
  }
  const SyntaxTree& view_tree = catalog_->definition(view.definition);
  const auto* create_view = std::get_if<CreateViewStatement>(&view_tree.statement());
  if (create_view == nullptr || create_view->query.value >= view_tree.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "catalog view definition is invalid"));
  }
  struct ActiveViewGuard {
    std::vector<ViewId>* stack;
    ~ActiveViewGuard() { stack->pop_back(); }
  };
  active_views_->push_back(view_id);
  const ActiveViewGuard guard{.stack = active_views_};

  StatementBinder child(view_tree, impl_, catalog_, environment_, options_, next_source_id_,
                        active_views_, next_values_producer_id_);
  child.parameter_bindings_.resize(view_tree.expressions().size());
  child.query_source_preparations_.resize(view_tree.select_queries().size());
  child.query_bindings_.resize(view_tree.select_queries().size());
  if (auto with_ok = child.ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  if (child.HasMultirowValues()) {
    if (auto norm = child.NormalizeConstruction(); !norm.has_value()) {
      return std::unexpected(std::move(norm.error()));
    }
  }
  const SelectStatement& query = view_tree.select_query(create_view->query);
  PreparedQuerySources& prepared = child.query_source_preparations_[create_view->query.value];
  if (auto expanded =
          child.PrepareSources(SourceQueryPreparation{.syntax = &query, .prepared = &prepared});
      !expanded.has_value()) {
    return std::unexpected(std::move(expanded.error()));
  }
  auto columns = child.PrepareDerivedTableColumns(create_view->query);
  if (!columns.has_value()) {
    return std::unexpected(std::move(columns.error()));
  }
  if (!view.column_names.empty()) {
    if (view.column_names.size() != columns->size()) {
      return std::unexpected(BinderError(BindErrorCode::kColumnCountMismatch, span,
                                         "expected " + std::to_string(view.column_names.size()) +
                                             " columns for '" + view.name + "' but got " +
                                             std::to_string(columns->size())));
    }
    *columns = view.column_names;
    DeduplicateDerivedColumnNames(*columns);
  }
  return columns;
}

BindExpected<BoundQueryId> StatementBinder::BindViewSubquery(ViewId view_id, SourceSpan span) {
  const CatalogView& view = catalog_->view(view_id);
  if (std::ranges::find(*active_views_, view_id) != active_views_->end()) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                       "view " + view.name + " is circularly defined"));
  }
  const SyntaxTree& view_tree = catalog_->definition(view.definition);
  const auto* create_view = std::get_if<CreateViewStatement>(&view_tree.statement());
  if (create_view == nullptr || create_view->query.value >= view_tree.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "catalog view definition is invalid"));
  }
  struct ActiveViewGuard {
    std::vector<ViewId>* stack;
    ~ActiveViewGuard() { stack->pop_back(); }
  };
  active_views_->push_back(view_id);
  const ActiveViewGuard guard{.stack = active_views_};

  StatementBinder child(view_tree, impl_, catalog_, environment_, options_, next_source_id_,
                        active_views_, next_values_producer_id_);
  auto bound = child.BindViewRootAsNestedQuery(create_view->query, active_query_, span);
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  core_metadata_.resize(impl_->query_cores.size());
  return *bound;
}

BindExpected<BoundQueryId> StatementBinder::BindViewRootAsNestedQuery(SelectQueryId view_query,
                                                                      BoundQueryId parent_query,
                                                                      SourceSpan span) {
  if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                         "parameters are not allowed in views"));
    }
  }
  parameter_bindings_.resize(tree_.expressions().size());
  query_source_preparations_.resize(tree_.select_queries().size());
  query_bindings_.resize(tree_.select_queries().size());
  core_metadata_.resize(impl_->query_cores.size());

  const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = id,
      .parent = parent_query,
      .destination = BoundQueryDestination::kMaterialized,
  });
  const std::size_t expr_begin = impl_->expressions.size();
  active_query_ = id;
  outer_scope_ = nullptr;
  definition_name_scope_ = nullptr;
  active_syntax_query_flag_ = false;
  active_syntax_function_flag_ = false;
  active_on_origin_.reset();

  if (HasMultirowValues()) {
    if (auto norm = NormalizeConstruction(); !norm.has_value()) {
      return std::unexpected(std::move(norm.error()));
    }
  }

  if (auto bound = BindQueryWithSourceTypeInfo(tree_.select_query(view_query), false, view_query);
      !bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  for (std::size_t idx = expr_begin; idx < impl_->expression_origins.size(); ++idx) {
    impl_->expression_origins[idx].reset();
  }
  return id;
}

BindExpected<BoundSchemaDdl> StatementBinder::RunCreateView() {
  const auto& view = std::get<CreateViewStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  if (view.temporary) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, view.span,
                                       "TEMPORARY views are not supported"));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expr.span,
                                         "parameters are not allowed in views"));
    }
  }
  BindExpected<DecodedNameParts> parts = NameParts(view.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, view.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view view_name = parts->back();
  if (HasSqlitePrefix(view_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kObjectNameReserved, view.name.span,
                          "object name reserved for internal use: " + std::string{view_name}));
  }
  if (catalog_->FindIndex(view_name).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kViewAlreadyExists, view.name.span,
                          "there is already an index named " + std::string{view_name}));
  }
  if (catalog_->FindTable(view_name).has_value() || catalog_->FindView(view_name).has_value()) {
    if (!view.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kViewAlreadyExists, view.name.span,
                            "view " + std::string{view_name} + " already exists"));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kCreateView,
        .object_type = "view",
        .object_name = std::string{view_name},
        .target_name = std::string{view_name},
        .no_op = true,
    };
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  const std::size_t retained_begin = view.name.parts.back().begin().value();
  const std::size_t retained_end = view.span.end().value();
  std::string canonical_sql = "CREATE VIEW ";
  canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kCreateView,
      .object_type = "view",
      .object_name = std::string{view_name},
      .target_name = std::string{view_name},
      .canonical_sql = std::move(canonical_sql),
      .no_op = false,
  };
}

BindExpected<BoundSchemaDdl> StatementBinder::RunDropView() {
  const auto& drop = std::get<DropStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(drop.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, drop.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view view_name = parts->back();
  if (catalog_->FindTable(view_name).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kNoSuchView, drop.name.span,
                          "use DROP TABLE to delete table " + std::string{view_name}));
  }
  const std::optional<ViewId> existing = catalog_->FindView(view_name);
  if (!existing.has_value()) {
    if (!drop.if_exists) {
      return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchView, drop.name.span,
                                               "no such view: " + std::string{view_name}));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kDropView,
        .object_type = "view",
        .object_name = std::string{view_name},
        .no_op = true,
    };
  }
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kDropView,
      .object_type = "view",
      .object_name = catalog_->view(*existing).name,
      .no_op = false,
  };
}

BindExpected<BoundSchemaDdl> StatementBinder::RunCreateTrigger() {
  const auto& trigger = std::get<CreateTriggerStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  if (trigger.temporary) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.span,
                                       "TEMPORARY triggers are not supported"));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expr.span,
                                         "trigger cannot use variables"));
    }
  }
  BindExpected<DecodedNameParts> name_parts = NameParts(trigger.name);
  if (!name_parts.has_value()) {
    return std::unexpected(std::move(name_parts.error()));
  }
  if (name_parts->empty() || name_parts->size() > 2U ||
      (name_parts->size() == 2U && !NamesEqual(name_parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view trigger_name = name_parts->back();
  if (HasSqlitePrefix(trigger_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kObjectNameReserved, trigger.name.span,
                          "object name reserved for internal use: " + std::string{trigger_name}));
  }
  if (catalog_->FindTrigger(trigger_name).has_value()) {
    if (!trigger.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kTriggerAlreadyExists, trigger.name.span,
                            "trigger " + std::string{trigger_name} + " already exists"));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kCreateTrigger,
        .object_type = "trigger",
        .object_name = std::string{trigger_name},
        .no_op = true,
    };
  }
  BindExpected<DecodedNameParts> target_parts = NameParts(trigger.target);
  if (!target_parts.has_value()) {
    return std::unexpected(std::move(target_parts.error()));
  }
  if (target_parts->size() != 1U) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.target.span,
                                       "CREATE TRIGGER target table must be unqualified"));
  }
  const std::string_view target_req = target_parts->front();
  const std::optional<TableId> target_table = catalog_->FindTable(target_req);
  const std::optional<ViewId> target_view = catalog_->FindView(target_req);
  if (!target_table.has_value() && !target_view.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, trigger.target.span,
                                             "no such table: main." + std::string{target_req}));
  }
  if (target_table.has_value()) {
    if (HasSqlitePrefix(catalog_->table(*target_table).name)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.target.span,
                                         "cannot create trigger on system table"));
    }
    if (trigger.timing == TriggerTiming::kInsteadOf) {
      return std::unexpected(
          BinderError(BindErrorCode::kUnsupportedFeature, trigger.span,
                      "cannot create INSTEAD OF trigger on table: " + std::string{target_req}));
    }
  } else {
    if (trigger.timing != TriggerTiming::kInsteadOf) {
      const std::string timing_name = trigger.timing == TriggerTiming::kBefore ? "BEFORE" : "AFTER";
      return std::unexpected(BinderError(
          BindErrorCode::kUnsupportedFeature, trigger.span,
          "cannot create " + timing_name + " trigger on view: " + std::string{target_req}));
    }
  }
  for (const TriggerBodyStatement& body_stmt : trigger.body) {
    const auto check_unqualified = [](const QualifiedName& qname) -> BindExpected<void> {
      if (qname.parts.size() != 1U) {
        return std::unexpected(BinderError(
            BindErrorCode::kUnsupportedFeature, qname.span,
            "qualified table names are not allowed on INSERT, UPDATE, and DELETE statements "
            "within triggers"));
      }
      return {};
    };
    if (const auto* ins = std::get_if<InsertStatement>(&body_stmt); ins != nullptr) {
      if (!ins->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, ins->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(ins->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* upd = std::get_if<UpdateStatement>(&body_stmt); upd != nullptr) {
      if (!upd->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, upd->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(upd->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* del = std::get_if<DeleteStatement>(&body_stmt); del != nullptr) {
      if (!del->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, del->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(del->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  const std::string canonical_target = target_table.has_value()
                                           ? catalog_->table(*target_table).name
                                           : catalog_->view(*target_view).name;
  const std::size_t retained_begin = trigger.name.parts.back().begin().value();
  const std::size_t retained_end = trigger.span.end().value();
  std::string canonical_sql = "CREATE TRIGGER ";
  canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kCreateTrigger,
      .object_type = "trigger",
      .object_name = std::string{trigger_name},
      .target_name = canonical_target,
      .canonical_sql = std::move(canonical_sql),
      .no_op = false,
  };
}

BindExpected<BoundSchemaDdl> StatementBinder::RunDropTrigger() {
  const auto& drop = std::get<DropStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(drop.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, drop.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view trigger_name = parts->back();
  const std::optional<TriggerId> existing = catalog_->FindTrigger(trigger_name);
  if (!existing.has_value()) {
    if (!drop.if_exists) {
      return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTrigger, drop.name.span,
                                               "no such trigger: " + std::string{trigger_name}));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kDropTrigger,
        .object_type = "trigger",
        .object_name = std::string{trigger_name},
        .no_op = true,
    };
  }
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kDropTrigger,
      .object_type = "trigger",
      .object_name = catalog_->trigger(*existing).name,
      .no_op = false,
  };
}

BindExpected<BoundPragma> StatementBinder::RunPragma() {
  const auto& pragma = std::get<PragmaStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(pragma.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, pragma.name.span,
                                       "PRAGMA schema is not supported"));
  }
  const std::string_view name = parts->back();
  if (NamesEqual(name, "foreign_key_check")) {
    std::optional<std::string> target_name;
    if (pragma.has_value && pragma.value.has_value()) {
      auto raw = Dequote(*pragma.value);
      std::string target = raw.has_value() ? std::move(*raw) : std::string{SpanText(*pragma.value)};
      if (!catalog_->FindTable(target).has_value() && !catalog_->FindView(target).has_value()) {
        return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, *pragma.value,
                                                 "no such table: " + target));
      }
      target_name = std::move(target);
    }
    return BoundPragma{
        .kind = BoundPragmaKind::kForeignKeyCheck,
        .bool_value = std::nullopt,
        .target_name = std::move(target_name),
    };
  }
  BoundPragmaKind kind = BoundPragmaKind::kRecursiveTriggers;
  if (NamesEqual(name, "recursive_triggers")) {
    kind = BoundPragmaKind::kRecursiveTriggers;
  } else if (NamesEqual(name, "foreign_keys")) {
    kind = BoundPragmaKind::kForeignKeys;
  } else if (NamesEqual(name, "defer_foreign_keys")) {
    kind = BoundPragmaKind::kDeferForeignKeys;
  } else {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, pragma.name.span,
                                       "PRAGMA " + std::string{name} + " is not supported"));
  }
  if (!pragma.has_value || !pragma.value.has_value()) {
    return BoundPragma{.kind = kind, .bool_value = std::nullopt};
  }
  const SourceSpan value_span = *pragma.value;
  auto raw = Dequote(value_span);
  const std::string_view val_text = raw.has_value() ? std::string_view{*raw} : SpanText(value_span);
  if (NamesEqual(val_text, "on") || NamesEqual(val_text, "true") || NamesEqual(val_text, "yes")) {
    return BoundPragma{.kind = kind, .bool_value = true};
  }
  if (NamesEqual(val_text, "off") || NamesEqual(val_text, "false") || NamesEqual(val_text, "no")) {
    return BoundPragma{.kind = kind, .bool_value = false};
  }
  // Parse optional sign + whitespace + numeric prefix (matching SQLite boolean PRAGMA rules).
  std::string cleaned;
  cleaned.reserve(val_text.size());
  std::size_t pos = 0U;
  while (pos < val_text.size() && (val_text[pos] == ' ' || val_text[pos] == '\t')) {
    ++pos;
  }
  if (pos < val_text.size() && (val_text[pos] == '+' || val_text[pos] == '-')) {
    if (val_text[pos] == '-') {
      cleaned.push_back('-');
    }
    ++pos;
    while (pos < val_text.size() && (val_text[pos] == ' ' || val_text[pos] == '\t')) {
      ++pos;
    }
  }
  cleaned.append(val_text.substr(pos));
  std::int64_t parsed_int = 0;
  const auto [ptr, ec] =
      std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), parsed_int);
  if (ec == std::errc{} && ptr != cleaned.data()) {
    return BoundPragma{.kind = kind, .bool_value = parsed_int != 0};
  }
  return BoundPragma{.kind = kind, .bool_value = false};
}

}  // namespace modern_sqlite::binder_detail
