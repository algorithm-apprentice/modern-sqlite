#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

[[nodiscard]] BindExpected<double> ParseSchemaLikelihoodProbability(const SyntaxTree& tree,
                                                                    ExpressionId id,
                                                                    SourceSpan error_span) {
  const Expression& expr = UnparenthesizedExpression(tree, id);
  const auto* literal = std::get_if<LiteralExpression>(&expr.payload);
  if (literal == nullptr || literal->kind != LiteralKind::Real) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidLiteral, error_span,
                    "second argument to likelihood() must be a constant between 0.0 and 1.0"));
  }
  const std::string_view token = Slice(tree.source(), literal->token).value_or(Utf8View{}).bytes();
  const double parsed = internal::ParseSqliteReal(StripNumericUnderscores(token));
  if (parsed < 0.0 || parsed > 1.0) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidLiteral, error_span,
                    "second argument to likelihood() must be a constant between 0.0 and 1.0"));
  }
  return parsed;
}

namespace {

[[nodiscard]] BindExpected<void> ValidateSpecialSchemaFunctionCall(const SyntaxTree& tree,
                                                                   const FunctionCallExpression& fn,
                                                                   std::string_view fn_name,
                                                                   SourceSpan span) {
  const std::size_t argc = fn.arguments.size();
  if (NamesEqual(fn_name, "coalesce")) {
    if (argc < 2U) {
      return std::unexpected(BinderError(BindErrorCode::WrongFunctionArity, span,
                                         "wrong number of arguments to function coalesce()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "ifnull")) {
    if (argc != 2U) {
      return std::unexpected(BinderError(BindErrorCode::WrongFunctionArity, span,
                                         "wrong number of arguments to function ifnull()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "iif") || NamesEqual(fn_name, "if")) {
    if (argc < 2U) {
      return std::unexpected(
          BinderError(BindErrorCode::WrongFunctionArity, span,
                      "wrong number of arguments to function " + std::string{fn_name} + "()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "likely") || NamesEqual(fn_name, "unlikely")) {
    if (argc != 1U) {
      return std::unexpected(
          BinderError(BindErrorCode::WrongFunctionArity, span,
                      "wrong number of arguments to function " + std::string{fn_name} + "()"));
    }
    return {};
  }
  if (NamesEqual(fn_name, "likelihood")) {
    if (argc != 2U) {
      return std::unexpected(BinderError(BindErrorCode::WrongFunctionArity, span,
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
      if (parenthesized_root && literal->kind == LiteralKind::String) {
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
            (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp)
                ? "regexp"
                : "match";
        return std::unexpected(NoSuchFunctionError(span, fn_name));
      }
      pending.push_back(binary->left);
      pending.push_back(binary->right);
      if (binary->escape.has_value()) {
        pending.push_back(*binary->escape);
      }
    } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
               collate != nullptr) {
      auto name = Dequote(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      pending.push_back(collate->operand);
    } else if (std::holds_alternative<CastExpression>(expr.payload) ||
               std::holds_alternative<NullTestExpression>(expr.payload) ||
               std::holds_alternative<BetweenExpression>(expr.payload) ||
               std::holds_alternative<CaseExpression>(expr.payload) ||
               std::holds_alternative<InExpression>(expr.payload)) {
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { pending.push_back(child); });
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
                              NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if") ||
                              NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely") ||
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
          return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                             "misuse of aggregate function " + *fn_name + "()"));
        }
        if (is_scalar &&
            !environment_.functions().Resolve(*fn_name, fn->arguments.size()).has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::WrongFunctionArity, span,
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
    ExpressionId root, std::span<const std::string> column_names, bool allow_rowid) const {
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
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "parameters prohibited in CHECK constraints"));
    }
    if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "subqueries prohibited in CHECK constraints"));
    }
    if (std::holds_alternative<WildcardExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "wildcard prohibited in CHECK constraints"));
    }
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      if (ident->name.parts.size() != 1U) {
        return std::unexpected(
            BinderError(BindErrorCode::NoSuchColumn, span, "qualified column prohibited in CHECK"));
      }
      auto col_name = Dequote(ident->name.parts.front());
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      const bool exists =
          std::ranges::any_of(column_names,
                              [&](const std::string& col) { return NamesEqual(col, *col_name); }) ||
          (allow_rowid && IsRowIdName(*col_name));
      if (!exists) {
        return std::unexpected(
            BinderError(BindErrorCode::NoSuchColumn, span, "no such column: " + *col_name));
      }
      continue;
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      pending.push_back(unary->operand);
    } else if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload);
               binary != nullptr) {
      if (IsUnsupportedSchemaBinaryOp(binary->op)) {
        const std::string_view fn_name =
            (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp)
                ? "regexp"
                : "match";
        return std::unexpected(NoSuchFunctionError(span, fn_name));
      }
      pending.push_back(binary->left);
      pending.push_back(binary->right);
      if (binary->escape.has_value()) {
        pending.push_back(*binary->escape);
      }
    } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
               collate != nullptr) {
      auto name = Dequote(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      pending.push_back(collate->operand);
    } else if (std::holds_alternative<CastExpression>(expr.payload) ||
               std::holds_alternative<NullTestExpression>(expr.payload) ||
               std::holds_alternative<BetweenExpression>(expr.payload) ||
               std::holds_alternative<CaseExpression>(expr.payload) ||
               std::holds_alternative<InExpression>(expr.payload)) {
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { pending.push_back(child); });
    } else if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() || fn->over.has_value() ||
          fn->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                           "invalid function call in CHECK constraint"));
      }
      auto fn_name = Dequote(fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      const bool is_special = NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull") ||
                              NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if") ||
                              NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely") ||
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
          return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                             "misuse of aggregate function " + *fn_name + "()"));
        }
        if (!is_scalar) {
          return std::unexpected(NoSuchFunctionError(span, *fn_name));
        }
        if (!environment_.functions().Resolve(*fn_name, fn->arguments.size()).has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::WrongFunctionArity, span,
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

BindExpected<void> StatementBinder::ValidateCreateGeneratedExpression(
    ExpressionId root, std::span<const std::string> column_names) const {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId id = pending.back();
    pending.pop_back();
    const Expression& expr = tree_.expression(id);
    const SourceSpan span = expr.span;
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      pending.push_back(paren->inner);
      continue;
    }
    if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload); lit != nullptr) {
      if (lit->kind == LiteralKind::CurrentDate || lit->kind == LiteralKind::CurrentTime ||
          lit->kind == LiteralKind::CurrentTimestamp) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, span,
                        "non-deterministic functions prohibited in generated columns"));
      }
      if (auto valid_lit = ValidateLiteralToken(*lit, false); !valid_lit.has_value()) {
        return std::unexpected(std::move(valid_lit.error()));
      }
      const std::string_view token = SpanText(lit->token);
      if (lit->kind == LiteralKind::String && !token.empty() && token.front() == '"') {
        auto decoded = Dequote(lit->token);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        const bool exists = std::ranges::any_of(
            column_names, [&](const std::string& col) { return NamesEqual(col, *decoded); });
        if (!options_.enable_double_quoted_strings && !exists) {
          return std::unexpected(
              BinderError(BindErrorCode::NoSuchColumn, span, "no such column: " + *decoded));
        }
      }
      continue;
    }
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "parameters prohibited in generated columns"));
    }
    if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "subqueries prohibited in generated columns"));
    }
    if (std::holds_alternative<RaiseExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "RAISE() may only be used within a trigger-program"));
    }
    if (std::holds_alternative<WildcardExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "wildcard prohibited in generated columns"));
    }
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      if (ident->name.parts.size() != 1U) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, span,
                        "the \".\" operator is prohibited in generated columns"));
      }
      auto col_name = Dequote(ident->name.parts.front());
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      const bool exists = std::ranges::any_of(
          column_names, [&](const std::string& col) { return NamesEqual(col, *col_name); });
      const std::string_view raw_tok = SpanText(ident->name.parts.front());
      const bool dqs_literal =
          options_.enable_double_quoted_strings && !raw_tok.empty() && raw_tok.front() == '"';
      if (!exists && !dqs_literal && !internal::DefaultBooleanValue(tree_, *ident).has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::NoSuchColumn, span, "no such column: " + *col_name));
      }
      continue;
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      pending.push_back(unary->operand);
    } else if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload);
               binary != nullptr) {
      if (IsUnsupportedSchemaBinaryOp(binary->op)) {
        const std::string_view fn_name =
            (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp)
                ? "regexp"
                : "match";
        return std::unexpected(NoSuchFunctionError(span, fn_name));
      }
      pending.push_back(binary->left);
      pending.push_back(binary->right);
      if (binary->escape.has_value()) {
        pending.push_back(*binary->escape);
      }
    } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
               collate != nullptr) {
      auto name = Dequote(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      if (FindRegisteredCollation(*name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, collate->collation,
                                           "no such collation sequence: " + *name));
      }
      pending.push_back(collate->operand);
    } else if (std::holds_alternative<CastExpression>(expr.payload) ||
               std::holds_alternative<NullTestExpression>(expr.payload) ||
               std::holds_alternative<BetweenExpression>(expr.payload) ||
               std::holds_alternative<CaseExpression>(expr.payload) ||
               std::holds_alternative<InExpression>(expr.payload)) {
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { pending.push_back(child); });
    } else if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() || fn->over.has_value() ||
          fn->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                           "invalid function call in generated column"));
      }
      auto fn_name = Dequote(fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      const bool is_special = NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull") ||
                              NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if") ||
                              NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely") ||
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
          return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                             "misuse of aggregate function " + *fn_name + "()"));
        }
        if (!is_scalar) {
          return std::unexpected(NoSuchFunctionError(span, *fn_name));
        }
        auto resolved = environment_.functions().Resolve(*fn_name, fn->arguments.size());
        if (!resolved.has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::WrongFunctionArity, span,
                          "wrong number of arguments to function " + *fn_name + "()"));
        }
        if (!(**resolved).is_deterministic()) {
          return std::unexpected(
              BinderError(BindErrorCode::InvalidInput, span,
                          "non-deterministic functions prohibited in generated columns"));
        }
      }
      for (const ExpressionId arg : fn->arguments) {
        pending.push_back(arg);
      }
    }
  }
  return {};
}

BindExpected<void> StatementBinder::ValidateCreatePartialIndexWhere(
    ExpressionId root, std::string_view table_name, std::span<const std::string> column_names,
    bool has_rowid) const {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId id = pending.back();
    pending.pop_back();
    const Expression& expr = tree_.expression(id);
    const SourceSpan span = expr.span;
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      pending.push_back(paren->inner);
      continue;
    }
    if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload); lit != nullptr) {
      if (lit->kind == LiteralKind::CurrentDate || lit->kind == LiteralKind::CurrentTime ||
          lit->kind == LiteralKind::CurrentTimestamp) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, span,
                        "non-deterministic functions prohibited in partial index WHERE clauses"));
      }
      if (auto valid_lit = ValidateLiteralToken(*lit, false); !valid_lit.has_value()) {
        return std::unexpected(std::move(valid_lit.error()));
      }
      continue;
    }
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "parameters prohibited in partial index WHERE clauses"));
    }
    if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "subqueries prohibited in partial index WHERE clauses"));
    }
    if (std::holds_alternative<RaiseExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "RAISE() may only be used within a trigger-program"));
    }
    if (std::holds_alternative<WildcardExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "wildcard prohibited in partial index WHERE clauses"));
    }
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      SourceSpan col_span{};
      if (ident->name.parts.size() == 1U) {
        col_span = ident->name.parts.front();
      } else if (ident->name.parts.size() == 2U) {
        auto qual = Dequote(ident->name.parts[0]);
        if (!qual.has_value()) {
          return std::unexpected(std::move(qual.error()));
        }
        if (!NamesEqual(*qual, table_name)) {
          return std::unexpected(BinderError(
              BindErrorCode::NoSuchColumn, span,
              "no such column: " + *qual + "." + std::string{SpanText(ident->name.parts[1])}));
        }
        col_span = ident->name.parts[1];
      } else {
        return std::unexpected(BinderError(BindErrorCode::NoSuchColumn, span,
                                           "qualified column prohibited in partial index WHERE"));
      }
      auto col_name = Dequote(col_span);
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      const bool exists = std::ranges::any_of(
          column_names, [&](const std::string& col) { return NamesEqual(col, *col_name); });
      const bool is_rowid =
          has_rowid && (NamesEqual(*col_name, "rowid") || NamesEqual(*col_name, "_rowid_") ||
                        NamesEqual(*col_name, "oid"));
      const std::string_view raw_tok = SpanText(col_span);
      const bool dqs_literal = ident->name.parts.size() == 1U &&
                               options_.enable_double_quoted_strings && !raw_tok.empty() &&
                               raw_tok.front() == '"';
      const bool bool_lit = ident->name.parts.size() == 1U &&
                            internal::DefaultBooleanValue(tree_, *ident).has_value();
      if (!exists && !is_rowid && !dqs_literal && !bool_lit) {
        return std::unexpected(
            BinderError(BindErrorCode::NoSuchColumn, span, "no such column: " + *col_name));
      }
      continue;
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      pending.push_back(unary->operand);
    } else if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload);
               binary != nullptr) {
      if (IsUnsupportedSchemaBinaryOp(binary->op)) {
        const std::string_view fn_name =
            (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp)
                ? "regexp"
                : "match";
        return std::unexpected(NoSuchFunctionError(span, fn_name));
      }
      pending.push_back(binary->left);
      pending.push_back(binary->right);
      if (binary->escape.has_value()) {
        pending.push_back(*binary->escape);
      }
    } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
               collate != nullptr) {
      auto name = Dequote(collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      if (FindRegisteredCollation(*name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, collate->collation,
                                           "no such collation sequence: " + *name));
      }
      pending.push_back(collate->operand);
    } else if (std::holds_alternative<CastExpression>(expr.payload) ||
               std::holds_alternative<NullTestExpression>(expr.payload) ||
               std::holds_alternative<BetweenExpression>(expr.payload) ||
               std::holds_alternative<CaseExpression>(expr.payload) ||
               std::holds_alternative<InExpression>(expr.payload)) {
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { pending.push_back(child); });
    } else if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() || fn->over.has_value() ||
          fn->name.parts.size() != 1U) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                           "invalid function call in partial index WHERE clause"));
      }
      auto fn_name = Dequote(fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      const bool is_special = NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull") ||
                              NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if") ||
                              NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely") ||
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
          return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                             "misuse of aggregate function " + *fn_name + "()"));
        }
        if (!is_scalar) {
          return std::unexpected(NoSuchFunctionError(span, *fn_name));
        }
        const auto resolved = environment_.functions().Resolve(*fn_name, fn->arguments.size());
        if (!resolved.has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::WrongFunctionArity, span,
                          "wrong number of arguments to function " + *fn_name + "()"));
        }
        if (!(**resolved).is_deterministic()) {
          return std::unexpected(
              BinderError(BindErrorCode::InvalidInput, span,
                          "non-deterministic functions prohibited in partial index WHERE clauses"));
        }
      }
      for (const ExpressionId arg : fn->arguments) {
        pending.push_back(arg);
      }
    }
  }
  return {};
}

BindExpected<void> StatementBinder::BindTargetGeneratedColumns(BoundMutationTarget& target,
                                                               bool publish_source) {
  const CatalogTable& catalog_table = catalog_->table(target.table);
  if (!catalog_table.has_generated_columns) {
    return {};
  }
  if (publish_source && !target.check_source_id.has_value()) {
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

  struct PendingGen {
    ColumnId column{};
    GeneratedColumnKind kind = GeneratedColumnKind::Virtual;
    BoundExpressionId expression{0};
    std::vector<bool> deps{};
  };
  std::vector<PendingGen> pending;
  for (std::size_t col_idx = 0; col_idx < catalog_table.columns.size(); ++col_idx) {
    const CatalogColumn& col = catalog_table.columns[col_idx];
    if (!col.is_generated()) {
      continue;
    }
    if (!col.generated_expression.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, target.span,
                                         "generated column expression is missing"));
    }
    std::vector<bool> refs(target.columns.size(), false);
    auto bound = BindSchemaExpression(catalog_->definition(col.generated_expression->definition),
                                      col.generated_expression->expression, target.span, &target,
                                      true, &refs, nullptr, false, true);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    pending.push_back(PendingGen{
        .column = ColumnId{col_idx},
        .kind = col.generated_kind,
        .expression = *bound,
        .deps = std::move(refs),
    });
  }

  // Topological sort over generated columns (detecting self-loops and mutual cycles).
  std::vector<bool> available(catalog_table.columns.size(), true);
  for (const PendingGen& g : pending) {
    available[g.column.value] = false;
  }
  std::vector<bool> emitted(pending.size(), false);
  target.generated_columns.clear();
  target.generated_columns.reserve(pending.size());
  std::size_t remaining = pending.size();
  while (remaining > 0U) {
    bool progressed = false;
    for (std::size_t i = 0; i < pending.size(); ++i) {
      if (emitted[i]) {
        continue;
      }
      bool ready = true;
      for (std::size_t dep = 0; dep < pending[i].deps.size(); ++dep) {
        if (pending[i].deps[dep] && !available[dep]) {
          ready = false;
          break;
        }
      }
      if (!ready) {
        continue;
      }
      emitted[i] = true;
      available[pending[i].column.value] = true;
      target.generated_columns.push_back(BoundGeneratedColumn{
          .column = pending[i].column,
          .kind = pending[i].kind,
          .expression = pending[i].expression,
      });
      --remaining;
      progressed = true;
    }
    if (!progressed) {
      for (std::size_t i = 0; i < pending.size(); ++i) {
        if (!emitted[i]) {
          const std::string& cname = catalog_table.columns[pending[i].column.value].name;
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, target.span,
                                             "generated column loop on \"" + cname + "\""));
        }
      }
    }
  }
  return {};
}

BindExpected<void> StatementBinder::BindTargetCheckConstraints(BoundMutationTarget& target,
                                                               bool publish_source) {
  const CatalogTable& catalog_table = catalog_->table(target.table);
  if (catalog_table.check_constraints.empty()) {
    return {};
  }
  if (publish_source && !target.check_source_id.has_value()) {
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

BindExpected<void> StatementBinder::BindTargetPartialIndexPredicates(BoundMutationTarget& target,
                                                                     bool publish_source) {
  const CatalogTable& catalog_table = catalog_->table(target.table);
  const bool needs_schema_binding =
      std::ranges::any_of(target.indexes, [&](const BoundIndexMaintenance& m) {
        const CatalogIndex& idx = catalog_->index(m.index);
        if (idx.partial_predicate.has_value()) {
          return true;
        }
        for (std::size_t t = 0U; t < idx.key_term_count && t < idx.terms.size(); ++t) {
          if (std::holds_alternative<SchemaExpression>(idx.terms[t].target)) {
            return true;
          }
        }
        return false;
      });
  if (!needs_schema_binding) {
    return {};
  }
  if (publish_source && !target.check_source_id.has_value()) {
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
  for (BoundIndexMaintenance& maintenance : target.indexes) {
    const CatalogIndex& catalog_index = catalog_->index(maintenance.index);
    for (std::size_t t = 0U; t < catalog_index.key_term_count && t < maintenance.terms.size();
         ++t) {
      const auto* expr_ref = std::get_if<SchemaExpression>(&catalog_index.terms[t].target);
      if (expr_ref == nullptr) {
        continue;
      }
      std::vector<bool> refs_col(target.columns.size(), false);
      bool refs_rowid = false;
      auto bound = BindSchemaExpression(
          catalog_->definition(expr_ref->definition), expr_ref->expression, target.span, &target,
          true, &refs_col, &refs_rowid, /*allow_rowid=*/false, /*require_deterministic=*/true,
          /*expand_virtual_columns=*/false, ExpressionFlagSource::ExplicitProperties,
          /*allow_table_qualified=*/false);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      maintenance.terms[t].expression = *bound;
      maintenance.terms[t].references_column = std::move(refs_col);
      maintenance.terms[t].references_rowid = refs_rowid;
    }
    if (!catalog_index.partial_predicate.has_value()) {
      continue;
    }
    std::vector<bool> refs_col(target.columns.size(), false);
    bool refs_rowid = false;
    auto bound = BindSchemaExpression(
        catalog_->definition(catalog_index.partial_predicate->definition),
        catalog_index.partial_predicate->expression, target.span, &target, true, &refs_col,
        &refs_rowid, /*allow_rowid=*/!catalog_table.without_rowid, /*require_deterministic=*/true,
        /*expand_virtual_columns=*/false, ExpressionFlagSource::ExplicitProperties,
        /*allow_table_qualified=*/true);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    maintenance.partial_predicate = *bound;
    maintenance.partial_references_column = std::move(refs_col);
    maintenance.partial_references_rowid = refs_rowid;
  }
  return {};
}

BindExpected<void> StatementBinder::BindCreateIndexTargetAndPartial(
    const CreateIndexStatement& index, TableId table_id,
    std::span<const std::uint8_t> expression_terms, BoundCreateIndex::Impl& output) {
  if (auto init = InitializeCommon(); !init.has_value()) {
    return std::unexpected(std::move(init.error()));
  }
  const CatalogTable& table = catalog_->table(table_id);
  BoundMutationTarget target{
      .table = table_id,
      .root_page = table.root_page,
      .database_index = table.database_index,
      .table_name = table.name,
      .span = index.table.span,
      .rowid_alias = table.rowid_alias,
      .rowid_primary_key_conflict = table.rowid_primary_key_conflict,
      .autoincrement = table.autoincrement,
      .without_rowid = table.without_rowid,
      .strict = table.strict,
      .has_virtual_columns = table.has_virtual_columns,
      .stored_column_count = table.stored_column_count,
  };
  target.columns.reserve(table.columns.size());
  for (std::size_t col_idx = 0; col_idx < table.columns.size(); ++col_idx) {
    const CatalogColumn& column = table.columns[col_idx];
    target.columns.push_back(BoundMutationColumn{
        .column = ColumnId{col_idx},
        .name = column.name,
        .declared_type = column.declared_type.has_value()
                             ? std::optional<std::string_view>{*column.declared_type}
                             : std::nullopt,
        .affinity = column.affinity,
        .not_null = column.effective_not_null_conflict.has_value(),
        .not_null_conflict = column.effective_not_null_conflict.value_or(ConflictAction::Default),
        .has_default = column.default_expression.has_value(),
        .missing_record_value = column.missing_record_value,
        .rowid_alias = table.rowid_alias == ColumnId{col_idx},
        .generated_kind = column.generated_kind,
        .storage_index = column.storage_index,
    });
  }
  if (auto gen = BindTargetGeneratedColumns(target, true); !gen.has_value()) {
    return std::unexpected(std::move(gen.error()));
  }
  const bool has_expr_term =
      std::ranges::any_of(expression_terms, [](std::uint8_t v) { return v != 0U; });
  if ((index.where.has_value() || has_expr_term) && !target.check_source_id.has_value()) {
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
  for (std::size_t t = 0U; t < expression_terms.size() && t < output.terms.size(); ++t) {
    if (!expression_terms[t]) {
      continue;
    }
    auto bound_term = BindSchemaExpression(
        tree_, index.terms[t].expression, index.terms[t].span, &target, true, nullptr, nullptr,
        /*allow_rowid=*/false, /*require_deterministic=*/true,
        /*expand_virtual_columns=*/false, ExpressionFlagSource::ExplicitProperties,
        /*allow_table_qualified=*/false);
    if (!bound_term.has_value()) {
      return std::unexpected(std::move(bound_term.error()));
    }
    output.terms[t].expression = *bound_term;
  }
  if (index.where.has_value()) {
    auto bound_where = BindSchemaExpression(
        tree_, *index.where, index.span, &target, true, nullptr, nullptr,
        /*allow_rowid=*/!table.without_rowid, /*require_deterministic=*/true,
        /*expand_virtual_columns=*/false, ExpressionFlagSource::ExplicitProperties,
        /*allow_table_qualified=*/true);
    if (!bound_where.has_value()) {
      return std::unexpected(std::move(bound_where.error()));
    }
    output.partial_predicate = *bound_where;
  }
  output.virtual_target.emplace(std::move(target));
  MoveCommon(output);
  return {};
}

BindExpected<void> StatementBinder::BindUpdateNotNullDefaults(BoundUpdate::Impl& update) {
  for (BoundMutationColumn& column : update.target.columns) {
    if (column.rowid_alias || !column.not_null || !column.has_default) {
      continue;
    }
    const ConflictAction effective =
        update.conflict != ConflictAction::Default ? update.conflict : column.not_null_conflict;
    if (effective != ConflictAction::Replace) {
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
    if (column.rowid_alias || column.generated_kind != GeneratedColumnKind::None) {
      continue;
    }
    const ConflictAction effective_nn =
        insert.conflict != ConflictAction::Default ? insert.conflict : column.not_null_conflict;
    const bool needed_for_replace =
        column.not_null && column.has_default && effective_nn == ConflictAction::Replace;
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
        (unary->op != UnaryOperator::Positive && unary->op != UnaryOperator::Negative)) {
      break;
    }
    if (unary->op == UnaryOperator::Negative) {
      const auto* literal = internal::UnaryNumericLiteral(tree, unary->operand);
      if (literal != nullptr &&
          (literal->kind == LiteralKind::Integer || literal->kind == LiteralKind::Real)) {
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
    if (origin == ConstantSyntaxOrigin::Schema && literal->kind == LiteralKind::Null &&
        IsExactlyTokenKind(token, TokenKind::Variable)) {
      return SqlValue{};
    }
    BindExpected<void> validated = ValidateLiteralToken(tree, *literal, true);
    if (!validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
    if (literal->kind == LiteralKind::CurrentDate || literal->kind == LiteralKind::CurrentTime ||
        literal->kind == LiteralKind::CurrentTimestamp) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, expression.span,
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
  if (const auto* cast = std::get_if<CastExpression>(&expression.payload); cast != nullptr) {
    auto inner = MaterializeSyntaxConstant(tree, cast->operand, origin);
    if (!inner.has_value()) {
      return std::unexpected(std::move(inner.error()));
    }
    const TypeAffinity target_aff = DetermineTypeAffinity(SpanText(tree, cast->type_name));
    CastTarget cast_target = CastTarget::Numeric;
    switch (target_aff) {
      case TypeAffinity::Integer:
        cast_target = CastTarget::Integer;
        break;
      case TypeAffinity::Real:
        cast_target = CastTarget::Real;
        break;
      case TypeAffinity::Text:
        cast_target = CastTarget::Text;
        break;
      case TypeAffinity::Blob:
      case TypeAffinity::None:
        cast_target = CastTarget::Blob;
        break;
      case TypeAffinity::Numeric:
        cast_target = CastTarget::Numeric;
        break;
    }
    return CastValue(std::move(*inner), cast_target);
  }
  return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, expression.span,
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

}  // namespace modern_sqlite::binder_detail
