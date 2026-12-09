#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

namespace {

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

[[nodiscard]] bool IsUnsupportedSchemaBinaryOp(BinaryOperator op) noexcept {
  return op == BinaryOperator::Regexp || op == BinaryOperator::NotRegexp ||
         op == BinaryOperator::Match || op == BinaryOperator::NotMatch;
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

BindExpected<BoundExpressionId> StatementBinder::BindSchemaExpression(
    const SyntaxTree& schema_tree, ExpressionId root, SourceSpan owner_span,
    const BoundMutationTarget* target, bool allow_columns, std::vector<bool>* references_column,
    bool* references_rowid, bool allow_rowid, bool require_deterministic,
    bool expand_virtual_columns, ExpressionFlagSource virtual_flag_source,
    bool allow_table_qualified) {
  enum class WorkKind : std::uint8_t {
    Enter,
    Finish,
    FinishVirtual,
  };
  struct WorkFrame {
    WorkKind kind = WorkKind::Enter;
    const SyntaxTree* tree = nullptr;
    ExpressionId expr_id{};
    std::size_t depth = 0U;
    double likelihood_prob = 0.0;
    TableId virtual_table{};
    ColumnId virtual_column{};
    std::optional<BoundSourceColumnId> virtual_source_column{};
  };

  const std::size_t saved_active_virtuals = active_virtual_columns_.size();
  struct RestoreActiveVirtuals {
    std::vector<std::pair<TableId, ColumnId>>& stack;
    std::size_t saved_size;
    ~RestoreActiveVirtuals() {
      while (stack.size() > saved_size) {
        stack.pop_back();
      }
    }
  };
  const RestoreActiveVirtuals active_guard{
      .stack = active_virtual_columns_,
      .saved_size = saved_active_virtuals,
  };

  std::vector<WorkFrame> work;
  work.reserve(32U);
  std::vector<BoundExpressionId> values;
  values.reserve(32U);

  const auto dequote_schema = [&](const SyntaxTree& tree,
                                  SourceSpan span) -> BindExpected<std::string> {
    auto decoded = internal::DequoteSqlToken(SpanText(tree, span));
    if (!decoded.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InvalidLiteral, owner_span,
                                         "unterminated quoted schema token"));
    }
    return std::move(*decoded);
  };

  enum class ResolvedSchemaColumn : std::uint8_t {
    NotFound,
    PushedValue,
    ScheduledVirtual,
  };
  const auto resolve_schema_column =
      [&](std::string_view name, std::size_t cur_depth) -> BindExpected<ResolvedSchemaColumn> {
    if (!allow_columns || target == nullptr) {
      return ResolvedSchemaColumn::NotFound;
    }
    for (std::size_t col_idx = 0; col_idx < target->columns.size(); ++col_idx) {
      if (NamesEqual(target->columns[col_idx].name, name)) {
        if (references_column != nullptr && col_idx < references_column->size()) {
          (*references_column)[col_idx] = true;
        }
        const CatalogColumn& catalog_col = catalog_->column(target->table, ColumnId{col_idx});
        const BoundSourceColumnId col_id{
            static_cast<std::uint32_t>(target->check_source_column_begin + col_idx)};
        if (expand_virtual_columns && catalog_col.is_virtual() &&
            target->check_source_id.has_value()) {
          if (!catalog_col.generated_expression.has_value()) {
            return std::unexpected(BinderError(BindErrorCode::InternalInvariant, owner_span,
                                               "virtual column metadata is incomplete"));
          }
          for (const auto& [active_tid, active_cid] : active_virtual_columns_) {
            if (active_tid == target->table && active_cid == ColumnId{col_idx}) {
              return std::unexpected(
                  BinderError(BindErrorCode::InvalidInput, owner_span,
                              "generated column loop on \"" + catalog_col.name + "\""));
            }
          }
          ++virtual_expansion_steps_;
          if (cur_depth + 1U > kMaximumExpressionConstructionDepth ||
              virtual_expansion_steps_ > 256U) {
            return std::unexpected(
                BinderError(BindErrorCode::ExpressionDepthExceeded, owner_span,
                            "virtual generated column expansion depth exceeded"));
          }
          active_virtual_columns_.emplace_back(target->table, ColumnId{col_idx});
          work.push_back(WorkFrame{
              .kind = WorkKind::FinishVirtual,
              .virtual_table = target->table,
              .virtual_column = ColumnId{col_idx},
              .virtual_source_column = col_id,
          });
          const SyntaxTree& def_tree =
              catalog_->definition(catalog_col.generated_expression->definition);
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &def_tree,
              .expr_id = catalog_col.generated_expression->expression,
              .depth = cur_depth + 1U,
          });
          return ResolvedSchemaColumn::ScheduledVirtual;
        }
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
        values.push_back(*expr);
        return ResolvedSchemaColumn::PushedValue;
      }
    }
    if (allow_rowid && IsRowIdName(name) && target->check_source_id.has_value()) {
      if (references_rowid != nullptr) {
        *references_rowid = true;
      }
      if (target->rowid_alias.has_value() && references_column != nullptr &&
          target->rowid_alias->value < references_column->size()) {
        (*references_column)[target->rowid_alias->value] = true;
      }
      ExpressionProperties props;
      props.affinity = TypeAffinity::Integer;
      auto expr =
          AppendExpression(owner_span, BoundRowIdExpression{.source = *target->check_source_id},
                           props, ExpressionFlagSource::ExplicitProperties);
      if (!expr.has_value()) {
        return std::unexpected(std::move(expr.error()));
      }
      values.push_back(*expr);
      return ResolvedSchemaColumn::PushedValue;
    }
    return ResolvedSchemaColumn::NotFound;
  };

  work.push_back(WorkFrame{
      .kind = WorkKind::Enter,
      .tree = &schema_tree,
      .expr_id = root,
      .depth = 0U,
  });

  while (!work.empty()) {
    const WorkFrame frame = work.back();
    work.pop_back();

    if (frame.kind == WorkKind::FinishVirtual) {
      if (active_virtual_columns_.size() > saved_active_virtuals) {
        active_virtual_columns_.pop_back();
      }
      if (values.empty()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, owner_span,
                                           "virtual column evaluation stack underflow"));
      }
      const BoundExpressionId value_expr = values.back();
      values.pop_back();
      const CatalogTable& tbl = catalog_->table(frame.virtual_table);
      const CatalogColumn& col = tbl.columns[frame.virtual_column.value];
      auto col_coll = InternOptionalCollation(col.collation_name, owner_span);
      if (!col_coll.has_value()) {
        return std::unexpected(std::move(col_coll.error()));
      }
      const bool check_strict =
          tbl.strict && col.declared_type.has_value() && !NamesEqual(*col.declared_type, "ANY");
      const BoundAffinityExpression aff_expr{
          .operand = value_expr,
          .affinity = col.affinity,
          .check_strict = check_strict,
          .catalog_table = frame.virtual_table,
          .catalog_column = frame.virtual_column,
          .source_column = frame.virtual_source_column,
      };
      ExpressionProperties out_props = PropagatedExplicitProperties(std::array{value_expr});
      out_props.affinity = col.affinity;
      out_props.collation = *col_coll;
      out_props.explicit_collation = false;
      auto wrapped = AppendExpression(owner_span, aff_expr, out_props, virtual_flag_source);
      if (!wrapped.has_value()) {
        return std::unexpected(std::move(wrapped.error()));
      }
      values.push_back(*wrapped);
      continue;
    }

    const SyntaxTree& cur_tree = *frame.tree;
    const Expression& expr = cur_tree.expression(frame.expr_id);

    if (frame.kind == WorkKind::Enter) {
      if (frame.depth > kMaximumExpressionConstructionDepth) {
        return std::unexpected(BinderError(BindErrorCode::ExpressionDepthExceeded, owner_span,
                                           "schema expression depth exceeded"));
      }
      if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload);
          paren != nullptr) {
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = paren->inner,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* literal = std::get_if<LiteralExpression>(&expr.payload); literal != nullptr) {
        if (literal->kind == LiteralKind::CurrentDate ||
            literal->kind == LiteralKind::CurrentTime ||
            literal->kind == LiteralKind::CurrentTimestamp) {
          if (require_deterministic) {
            return std::unexpected(
                BinderError(BindErrorCode::InvalidInput, owner_span,
                            "non-deterministic functions prohibited in generated columns"));
          }
          ExpressionProperties props;
          props.has_function_flag = true;
          auto out = AppendExpression(owner_span, BoundCurrentTimeExpression{.kind = literal->kind},
                                      props, ExpressionFlagSource::ExplicitProperties);
          if (!out.has_value()) {
            return std::unexpected(std::move(out.error()));
          }
          values.push_back(*out);
          continue;
        }
        const std::string_view token = SpanText(cur_tree, literal->token);
        if (literal->kind == LiteralKind::True || literal->kind == LiteralKind::False) {
          auto col = resolve_schema_column(token, frame.depth);
          if (!col.has_value()) {
            return std::unexpected(std::move(col.error()));
          }
          if (*col != ResolvedSchemaColumn::NotFound) {
            continue;
          }
          auto out =
              AppendBooleanConstant(literal->kind == LiteralKind::True, owner_span, std::nullopt);
          if (!out.has_value()) {
            return std::unexpected(std::move(out.error()));
          }
          values.push_back(*out);
          continue;
        }
        if (literal->kind == LiteralKind::String && !token.empty() && token.front() == '"') {
          auto decoded = dequote_schema(cur_tree, literal->token);
          if (!decoded.has_value()) {
            return std::unexpected(std::move(decoded.error()));
          }
          auto col = resolve_schema_column(*decoded, frame.depth);
          if (!col.has_value()) {
            return std::unexpected(std::move(col.error()));
          }
          if (*col != ResolvedSchemaColumn::NotFound) {
            continue;
          }
          if (!options_.enable_double_quoted_strings && allow_columns) {
            return std::unexpected(BinderError(BindErrorCode::NoSuchColumn, owner_span,
                                               "no such column: " + *decoded));
          }
          auto out = AppendExpression(
              owner_span, BoundLiteralExpression{.value = SqlValue::Text(std::move(*decoded))}, {},
              ExpressionFlagSource::ExplicitProperties);
          if (!out.has_value()) {
            return std::unexpected(std::move(out.error()));
          }
          values.push_back(*out);
          continue;
        }
        if (!allow_columns && literal->kind == LiteralKind::String && !IsQuotedToken(token)) {
          auto out = AppendExpression(
              owner_span, BoundLiteralExpression{.value = SqlValue::Text(std::string{token})}, {},
              ExpressionFlagSource::ExplicitProperties);
          if (!out.has_value()) {
            return std::unexpected(std::move(out.error()));
          }
          values.push_back(*out);
          continue;
        }
        auto value = MaterializeLiteralValue(literal->kind, token, owner_span);
        if (!value.has_value()) {
          return std::unexpected(std::move(value.error()));
        }
        // Do not set numeric_token_kind because schema_tree spans do not index the DML source.
        auto out = AppendExpression(owner_span, BoundLiteralExpression{.value = std::move(*value)},
                                    {}, ExpressionFlagSource::ExplicitProperties);
        if (!out.has_value()) {
          return std::unexpected(std::move(out.error()));
        }
        values.push_back(*out);
        continue;
      }
      if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
        if (!allow_columns) {
          if (const auto boolean = internal::DefaultBooleanValue(cur_tree, *ident);
              boolean.has_value()) {
            auto out = AppendBooleanConstant(*boolean, owner_span, std::nullopt);
            if (!out.has_value()) {
              return std::unexpected(std::move(out.error()));
            }
            values.push_back(*out);
            continue;
          }
          return std::unexpected(BinderError(BindErrorCode::InvalidDefault, owner_span,
                                             "default value is not constant"));
        }
        SourceSpan col_span{};
        if (ident->name.parts.size() == 1U) {
          col_span = ident->name.parts.front();
        } else if (allow_table_qualified && target != nullptr && ident->name.parts.size() == 2U) {
          auto qualifier = dequote_schema(cur_tree, ident->name.parts[0]);
          if (!qualifier.has_value()) {
            return std::unexpected(std::move(qualifier.error()));
          }
          if (!NamesEqual(*qualifier, target->table_name)) {
            return std::unexpected(
                BinderError(BindErrorCode::NoSuchColumn, owner_span,
                            "no such column: " + *qualifier + "." +
                                std::string{SpanText(cur_tree, ident->name.parts[1])}));
          }
          col_span = ident->name.parts[1];
        } else {
          return std::unexpected(BinderError(BindErrorCode::NoSuchColumn, owner_span,
                                             "qualified column prohibited in CHECK"));
        }
        auto col_name = dequote_schema(cur_tree, col_span);
        if (!col_name.has_value()) {
          return std::unexpected(std::move(col_name.error()));
        }
        auto resolved = resolve_schema_column(*col_name, frame.depth);
        if (!resolved.has_value()) {
          return std::unexpected(std::move(resolved.error()));
        }
        if (*resolved != ResolvedSchemaColumn::NotFound) {
          continue;
        }
        const std::string_view raw_tok = SpanText(cur_tree, col_span);
        if (ident->name.parts.size() == 1U && options_.enable_double_quoted_strings &&
            !raw_tok.empty() && raw_tok.front() == '"') {
          auto out = AppendExpression(
              owner_span, BoundLiteralExpression{.value = SqlValue::Text(std::move(*col_name))}, {},
              ExpressionFlagSource::ExplicitProperties);
          if (!out.has_value()) {
            return std::unexpected(std::move(out.error()));
          }
          values.push_back(*out);
          continue;
        }
        if (ident->name.parts.size() == 1U) {
          if (const auto boolean = internal::DefaultBooleanValue(cur_tree, *ident);
              boolean.has_value()) {
            auto out = AppendBooleanConstant(*boolean, owner_span, std::nullopt);
            if (!out.has_value()) {
              return std::unexpected(std::move(out.error()));
            }
            values.push_back(*out);
            continue;
          }
        }
        return std::unexpected(
            BinderError(BindErrorCode::NoSuchColumn, owner_span, "no such column: " + *col_name));
      }
      if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
        if (unary->op == UnaryOperator::Negative) {
          if (const LiteralExpression* lit =
                  internal::UnaryNumericLiteral(cur_tree, unary->operand);
              lit != nullptr &&
              (lit->kind == LiteralKind::Integer || lit->kind == LiteralKind::Real)) {
            auto val = MaterializeLiteralValue(lit->kind, SpanText(cur_tree, lit->token),
                                               owner_span, true);
            if (!val.has_value()) {
              return std::unexpected(std::move(val.error()));
            }
            auto out =
                AppendExpression(owner_span, BoundLiteralExpression{.value = std::move(*val)}, {},
                                 ExpressionFlagSource::ExplicitProperties);
            if (!out.has_value()) {
              return std::unexpected(std::move(out.error()));
            }
            values.push_back(*out);
            continue;
          }
        }
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = unary->operand,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload); binary != nullptr) {
        if (IsUnsupportedSchemaBinaryOp(binary->op)) {
          const std::string_view fn_name =
              (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp)
                  ? "regexp"
                  : "match";
          return NoSuchFunction(owner_span, fn_name);
        }
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        if (binary->escape.has_value()) {
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = *binary->escape,
              .depth = frame.depth + 1U,
          });
        }
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = binary->right,
            .depth = frame.depth + 1U,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = binary->left,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* collate = std::get_if<CollateExpression>(&expr.payload); collate != nullptr) {
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = collate->operand,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* cast = std::get_if<CastExpression>(&expr.payload); cast != nullptr) {
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = cast->operand,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* null_test = std::get_if<NullTestExpression>(&expr.payload);
          null_test != nullptr) {
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = null_test->operand,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* between = std::get_if<BetweenExpression>(&expr.payload); between != nullptr) {
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = between->high,
            .depth = frame.depth + 1U,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = between->low,
            .depth = frame.depth + 1U,
        });
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = between->operand,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* case_expr = std::get_if<CaseExpression>(&expr.payload);
          case_expr != nullptr) {
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        if (case_expr->else_expression.has_value()) {
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = *case_expr->else_expression,
              .depth = frame.depth + 1U,
          });
        }
        for (std::size_t idx = case_expr->branches.size(); idx > 0U; --idx) {
          const CaseWhenClause& branch = case_expr->branches[idx - 1U];
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = branch.then,
              .depth = frame.depth + 1U,
          });
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = branch.when,
              .depth = frame.depth + 1U,
          });
        }
        if (case_expr->base.has_value()) {
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = *case_expr->base,
              .depth = frame.depth + 1U,
          });
        }
        continue;
      }
      if (const auto* in_expr = std::get_if<InExpression>(&expr.payload); in_expr != nullptr) {
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        for (std::size_t idx = in_expr->values.size(); idx > 0U; --idx) {
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = in_expr->values[idx - 1U],
              .depth = frame.depth + 1U,
          });
        }
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &cur_tree,
            .expr_id = in_expr->operand,
            .depth = frame.depth + 1U,
        });
        continue;
      }
      if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
        if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() ||
            fn->over.has_value() || fn->name.parts.size() != 1U) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, owner_span,
                                             "unsupported function in schema expr"));
        }
        auto fn_name = dequote_schema(cur_tree, fn->name.parts.front());
        if (!fn_name.has_value()) {
          return std::unexpected(std::move(fn_name.error()));
        }
        if (NamesEqual(*fn_name, "likelihood")) {
          if (fn->arguments.size() != 2U) {
            return WrongArity(owner_span, *fn_name);
          }
          auto prob = ParseSchemaLikelihoodProbability(cur_tree, fn->arguments[1], owner_span);
          if (!prob.has_value()) {
            return std::unexpected(std::move(prob.error()));
          }
          work.push_back(WorkFrame{
              .kind = WorkKind::Finish,
              .tree = &cur_tree,
              .expr_id = frame.expr_id,
              .depth = frame.depth,
              .likelihood_prob = *prob,
          });
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = fn->arguments[0],
              .depth = frame.depth + 1U,
          });
          continue;
        }
        work.push_back(WorkFrame{
            .kind = WorkKind::Finish,
            .tree = &cur_tree,
            .expr_id = frame.expr_id,
            .depth = frame.depth,
        });
        for (std::size_t idx = fn->arguments.size(); idx > 0U; --idx) {
          work.push_back(WorkFrame{
              .kind = WorkKind::Enter,
              .tree = &cur_tree,
              .expr_id = fn->arguments[idx - 1U],
              .depth = frame.depth + 1U,
          });
        }
        continue;
      }
      return std::unexpected(
          BinderError(BindErrorCode::InvalidInput, owner_span, "unsupported schema expression"));
    }

    // WorkKind::Finish
    if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
      const BoundExpressionId operand = values.back();
      values.pop_back();
      BoundUnaryOperation op = BoundUnaryOperation::Positive;
      switch (unary->op) {
        case UnaryOperator::Positive:
          op = BoundUnaryOperation::Positive;
          break;
        case UnaryOperator::Negative:
          op = BoundUnaryOperation::Negative;
          break;
        case UnaryOperator::BitwiseNot:
          op = BoundUnaryOperation::BitwiseNot;
          break;
        case UnaryOperator::Not:
          op = BoundUnaryOperation::LogicalNot;
          break;
      }
      auto out = AppendBoundUnary(op, operand, owner_span, ConstructionProperties{});
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload); binary != nullptr) {
      std::optional<BoundExpressionId> escape;
      if (binary->escape.has_value()) {
        escape = values.back();
        values.pop_back();
      }
      const BoundExpressionId right = values.back();
      values.pop_back();
      const BoundExpressionId left = values.back();
      values.pop_back();
      if (binary->op == BinaryOperator::JsonExtract ||
          binary->op == BinaryOperator::JsonExtractText) {
        const std::string_view fn_name =
            binary->op == BinaryOperator::JsonExtractText ? "->>" : "->";
        auto resolved = environment_.functions().Resolve(fn_name, 2U);
        if (!resolved.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::NoSuchFunction, owner_span,
                                             std::string{resolved.error().message()}));
        }
        if (require_deterministic && !(**resolved).is_deterministic()) {
          return std::unexpected(
              BinderError(BindErrorCode::InvalidInput, owner_span,
                          "non-deterministic functions prohibited in schema expression"));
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
                                         .arguments = {left, right},
                                     },
                                     PropagatedExplicitProperties(std::array{left, right}),
                                     ExpressionFlagSource::ExplicitProperties);
        if (!call.has_value()) {
          return std::unexpected(std::move(call.error()));
        }
        values.push_back(*call);
        continue;
      }
      if (binary->op == BinaryOperator::Like || binary->op == BinaryOperator::NotLike ||
          binary->op == BinaryOperator::Glob || binary->op == BinaryOperator::NotGlob) {
        const bool is_glob =
            binary->op == BinaryOperator::Glob || binary->op == BinaryOperator::NotGlob;
        const bool negated =
            binary->op == BinaryOperator::NotLike || binary->op == BinaryOperator::NotGlob;
        const std::size_t arity = (!is_glob && escape.has_value()) ? 3U : 2U;
        auto resolved = environment_.functions().Resolve(is_glob ? "glob" : "like", arity);
        if (!resolved.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::NoSuchFunction, owner_span,
                                             std::string{resolved.error().message()}));
        }
        if (require_deterministic && !(**resolved).is_deterministic()) {
          return std::unexpected(
              BinderError(BindErrorCode::InvalidInput, owner_span,
                          "non-deterministic functions prohibited in schema expression"));
        }
        auto fn_id = InternFunction(**resolved, owner_span);
        if (!fn_id.has_value()) {
          return std::unexpected(std::move(fn_id.error()));
        }
        auto coll = InternCollation("BINARY", owner_span);
        if (!coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
        std::vector<BoundExpressionId> call_args = {right, left};
        ExpressionProperties props = PropagatedExplicitProperties(std::array{left, right});
        if (arity == 3U && escape.has_value()) {
          call_args.push_back(*escape);
          props = PropagatedExplicitProperties(std::array{left, right, *escape});
        }
        auto call = AppendExpression(owner_span,
                                     BoundScalarCallExpression{
                                         .function = *fn_id,
                                         .collation = *coll,
                                         .arguments = std::move(call_args),
                                     },
                                     props, ExpressionFlagSource::ExplicitProperties);
        if (!call.has_value()) {
          return std::unexpected(std::move(call.error()));
        }
        if (!negated) {
          values.push_back(*call);
          continue;
        }
        auto neg = AppendBoundUnary(BoundUnaryOperation::LogicalNot, *call, owner_span,
                                    ConstructionProperties{});
        if (!neg.has_value()) {
          return std::unexpected(std::move(neg.error()));
        }
        values.push_back(*neg);
        continue;
      }
      if (binary->op == BinaryOperator::Is || binary->op == BinaryOperator::IsNot) {
        if (const std::optional<bool> truth = TruthLiteral(right); truth.has_value()) {
          auto out = AppendExpression(
              owner_span,
              BoundTruthTestExpression{
                  .operand = left,
                  .expected = *truth ? BoundTruthValue::True : BoundTruthValue::False,
                  .negated = binary->op == BinaryOperator::IsNot,
              },
              PropagatedExplicitProperties(std::array{left, right}),
              ExpressionFlagSource::ExplicitProperties);
          if (!out.has_value()) {
            return std::unexpected(std::move(out.error()));
          }
          values.push_back(*out);
          continue;
        }
        if (IsDirectNullLiteral(right)) {
          auto coll = InternCollation("BINARY", owner_span);
          if (!coll.has_value()) {
            return std::unexpected(std::move(coll.error()));
          }
          auto out = AppendExpression(owner_span,
                                      BoundComparisonExpression{
                                          .comparison = ToSqlComparison(binary->op),
                                          .affinity = TypeAffinity::None,
                                          .collation = *coll,
                                          .left = left,
                                          .right = right,
                                      },
                                      PropagatedExplicitProperties(std::array{left, right}),
                                      ExpressionFlagSource::ExplicitProperties);
          if (!out.has_value()) {
            return std::unexpected(std::move(out.error()));
          }
          values.push_back(*out);
          continue;
        }
      }
      BindExpected<BoundExpressionId> out =
          IsComparisonOperation(binary->op)
              ? AppendBoundComparison(ToSqlComparison(binary->op), left, right, owner_span,
                                      ConstructionProperties{})
              : AppendBoundBinary(ToBoundBinary(binary->op), left, right, owner_span,
                                  ConstructionProperties{});
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* collate = std::get_if<CollateExpression>(&expr.payload); collate != nullptr) {
      const BoundExpressionId operand = values.back();
      values.pop_back();
      auto name = dequote_schema(cur_tree, collate->collation);
      if (!name.has_value()) {
        return std::unexpected(std::move(name.error()));
      }
      auto coll = InternCollation(*name, owner_span);
      if (!coll.has_value()) {
        return std::unexpected(std::move(coll.error()));
      }
      ExpressionProperties props = Properties(operand);
      props.collation = *coll;
      props.explicit_collation = true;
      auto out = AppendExpression(owner_span,
                                  BoundCollateExpression{.operand = operand, .collation = *coll},
                                  props, ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* cast = std::get_if<CastExpression>(&expr.payload); cast != nullptr) {
      const BoundExpressionId operand = values.back();
      values.pop_back();
      const TypeAffinity affinity = DetermineTypeAffinity(SpanText(cur_tree, cast->type_name));
      CastTarget cast_target = CastTarget::Numeric;
      switch (affinity) {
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
      const ExpressionProperties operand_props = Properties(operand);
      ExpressionProperties props = PropagatedExplicitProperties(std::array{operand});
      props.affinity = affinity;
      props.collation = operand_props.collation;
      props.explicit_collation = operand_props.explicit_collation;
      auto out = AppendExpression(owner_span,
                                  BoundCastExpression{.operand = operand, .target = cast_target},
                                  props, ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* null_test = std::get_if<NullTestExpression>(&expr.payload);
        null_test != nullptr) {
      const BoundExpressionId operand = values.back();
      values.pop_back();
      auto null_lit = AppendExpression(owner_span, BoundLiteralExpression{.value = SqlValue{}}, {},
                                       ExpressionFlagSource::ExplicitProperties);
      if (!null_lit.has_value()) {
        return std::unexpected(std::move(null_lit.error()));
      }
      auto coll = InternCollation("BINARY", owner_span);
      if (!coll.has_value()) {
        return std::unexpected(std::move(coll.error()));
      }
      auto out = AppendExpression(
          owner_span,
          BoundComparisonExpression{
              .comparison = null_test->negated ? SqlComparison::IsNot : SqlComparison::Is,
              .affinity = TypeAffinity::None,
              .collation = *coll,
              .left = operand,
              .right = *null_lit,
          },
          PropagatedExplicitProperties(std::array{operand, *null_lit}),
          ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* between = std::get_if<BetweenExpression>(&expr.payload); between != nullptr) {
      const BoundExpressionId high = values.back();
      values.pop_back();
      const BoundExpressionId low = values.back();
      values.pop_back();
      const BoundExpressionId operand = values.back();
      values.pop_back();
      auto low_collation = SelectComparisonCollation(std::array{operand, low}, owner_span);
      if (!low_collation.has_value()) {
        return std::unexpected(std::move(low_collation.error()));
      }
      auto high_collation = SelectComparisonCollation(std::array{operand, high}, owner_span);
      if (!high_collation.has_value()) {
        return std::unexpected(std::move(high_collation.error()));
      }
      auto out = AppendExpression(owner_span,
                                  BoundBetweenExpression{
                                      .operand = operand,
                                      .low = low,
                                      .high = high,
                                      .low_affinity = SelectComparisonAffinity(
                                          Properties(operand).affinity, Properties(low).affinity),
                                      .low_collation = *low_collation,
                                      .high_affinity = SelectComparisonAffinity(
                                          Properties(operand).affinity, Properties(high).affinity),
                                      .high_collation = *high_collation,
                                      .negated = between->negated,
                                  },
                                  PropagatedExplicitProperties(std::array{operand, low, high}),
                                  ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* case_expr = std::get_if<CaseExpression>(&expr.payload); case_expr != nullptr) {
      const std::size_t count = (case_expr->base.has_value() ? 1U : 0U) +
                                case_expr->branches.size() * 2U +
                                (case_expr->else_expression.has_value() ? 1U : 0U);
      const std::size_t first = values.size() - count;
      std::vector<BoundExpressionId> children(values.begin() + static_cast<std::ptrdiff_t>(first),
                                              values.end());
      values.erase(values.begin() + static_cast<std::ptrdiff_t>(first), values.end());
      const ExpressionProperties props = PropagatedExplicitProperties(children);
      if (!case_expr->base.has_value()) {
        auto out = AppendExpression(owner_span,
                                    BoundConditionalExpression{.arguments = std::move(children)},
                                    props, ExpressionFlagSource::ExplicitProperties);
        if (!out.has_value()) {
          return std::unexpected(std::move(out.error()));
        }
        values.push_back(*out);
        continue;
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
      auto out = AppendExpression(owner_span,
                                  BoundCaseExpression{
                                      .base = base,
                                      .branches = std::move(branches),
                                      .else_expression = else_expr,
                                  },
                                  props, ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* in_expr = std::get_if<InExpression>(&expr.payload); in_expr != nullptr) {
      const std::size_t val_count = in_expr->values.size();
      const std::size_t first = values.size() - val_count;
      std::vector<BoundExpressionId> vals(values.begin() + static_cast<std::ptrdiff_t>(first),
                                          values.end());
      values.erase(values.begin() + static_cast<std::ptrdiff_t>(first), values.end());
      const BoundExpressionId operand = values.back();
      values.pop_back();
      const InSyntaxForm form = vals.empty() ? InSyntaxForm::EmptyPreserved : InSyntaxForm::List;
      auto out = FinishInBinding(*in_expr, owner_span, form, operand, std::move(vals));
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      auto fn_name = dequote_schema(cur_tree, fn->name.parts.front());
      if (!fn_name.has_value()) {
        return std::unexpected(std::move(fn_name.error()));
      }
      if (NamesEqual(*fn_name, "likelihood")) {
        const BoundExpressionId arg0 = values.back();
        values.pop_back();
        ExpressionProperties props = PropagatedExplicitProperties(std::array{arg0});
        props.has_function_flag = true;
        auto out = AppendExpression(owner_span,
                                    BoundLikelihoodExpression{
                                        .operand = arg0,
                                        .probability = frame.likelihood_prob,
                                    },
                                    props, ExpressionFlagSource::ExplicitProperties);
        if (!out.has_value()) {
          return std::unexpected(std::move(out.error()));
        }
        values.push_back(*out);
        continue;
      }
      const std::size_t arg_count = fn->arguments.size();
      const std::size_t first = values.size() - arg_count;
      std::vector<BoundExpressionId> args(values.begin() + static_cast<std::ptrdiff_t>(first),
                                          values.end());
      values.erase(values.begin() + static_cast<std::ptrdiff_t>(first), values.end());
      ExpressionProperties props = PropagatedExplicitProperties(args);
      props.has_function_flag = true;
      if (NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull")) {
        const bool is_ifnull = NamesEqual(*fn_name, "ifnull");
        if ((is_ifnull && args.size() != 2U) || (!is_ifnull && args.size() < 2U)) {
          return WrongArity(owner_span, *fn_name);
        }
        auto out =
            AppendExpression(owner_span, BoundCoalesceExpression{.arguments = std::move(args)},
                             props, ExpressionFlagSource::ExplicitProperties);
        if (!out.has_value()) {
          return std::unexpected(std::move(out.error()));
        }
        values.push_back(*out);
        continue;
      }
      if (NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if")) {
        if (args.size() < 2U) {
          return WrongArity(owner_span, *fn_name);
        }
        auto out =
            AppendExpression(owner_span, BoundConditionalExpression{.arguments = std::move(args)},
                             props, ExpressionFlagSource::ExplicitProperties);
        if (!out.has_value()) {
          return std::unexpected(std::move(out.error()));
        }
        values.push_back(*out);
        continue;
      }
      if (NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely")) {
        if (args.size() != 1U) {
          return WrongArity(owner_span, *fn_name);
        }
        auto out =
            AppendExpression(owner_span,
                             BoundLikelihoodExpression{
                                 .operand = args.front(),
                                 .probability = NamesEqual(*fn_name, "likely") ? 0.9375 : 0.0625,
                             },
                             props, ExpressionFlagSource::ExplicitProperties);
        if (!out.has_value()) {
          return std::unexpected(std::move(out.error()));
        }
        values.push_back(*out);
        continue;
      }
      auto resolved = environment_.functions().Resolve(*fn_name, args.size());
      if (!resolved.has_value()) {
        if (FunctionNameExists(*fn_name)) {
          return WrongArity(owner_span, *fn_name);
        }
        return NoSuchFunction(owner_span, *fn_name);
      }
      if (require_deterministic && !(**resolved).is_deterministic()) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, owner_span,
                        "non-deterministic functions prohibited in generated columns"));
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
      auto out = AppendExpression(owner_span,
                                  BoundScalarCallExpression{
                                      .function = *fn_id,
                                      .collation = *coll,
                                      .arguments = std::move(args),
                                  },
                                  props, ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(std::move(out.error()));
      }
      values.push_back(*out);
      continue;
    }
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, owner_span, "unsupported schema expression"));
  }
  if (values.size() != 1U) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, owner_span,
                                       "schema expression binding did not produce a single value"));
  }
  return values.back();
}

BindExpected<BoundExpressionId> StatementBinder::BindVirtualColumn(
    BoundSourceColumnId source_column, TableId table_id, ColumnId col_id, BoundSourceId source_id,
    std::size_t source_column_begin, bool attach_null_guard, SourceSpan span,
    ExpressionFlagSource flag_source) {
  const CatalogTable& table = catalog_->table(table_id);
  const CatalogColumn& col = table.columns[col_id.value];
  if (!col.is_virtual() || !col.generated_expression.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "virtual column metadata is incomplete"));
  }
  for (const auto& [active_tid, active_cid] : active_virtual_columns_) {
    if (active_tid == table_id && active_cid == col_id) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "generated column loop on \"" + col.name + "\""));
    }
  }
  const bool top_level_virtual = active_virtual_columns_.empty();
  if (top_level_virtual) {
    virtual_expansion_steps_ = 0U;
  }
  ++virtual_expansion_steps_;
  struct PopActiveVirtual {
    std::vector<std::pair<TableId, ColumnId>>& stack;
    std::size_t& steps;
    bool reset_steps = false;
    ~PopActiveVirtual() {
      stack.pop_back();
      if (reset_steps) {
        steps = 0U;
      }
    }
  };
  active_virtual_columns_.emplace_back(table_id, col_id);
  const PopActiveVirtual pop_guard{
      .stack = active_virtual_columns_,
      .steps = virtual_expansion_steps_,
      .reset_steps = top_level_virtual,
  };

  BoundMutationTarget read_target{
      .table = table_id,
      .root_page = table.root_page,
      .table_name = table.name,
      .span = span,
      .rowid_alias = table.rowid_alias,
      .strict = table.strict,
      .check_source_column_begin = source_column_begin,
      .check_source_id = source_id,
  };
  read_target.columns.reserve(table.columns.size());
  for (std::size_t c = 0; c < table.columns.size(); ++c) {
    const CatalogColumn& cc = table.columns[c];
    read_target.columns.push_back(BoundMutationColumn{
        .column = ColumnId{c},
        .name = cc.name,
        .declared_type = cc.declared_type.has_value()
                             ? std::optional<std::string_view>{*cc.declared_type}
                             : std::nullopt,
        .affinity = cc.affinity,
        .rowid_alias = table.rowid_alias == ColumnId{c},
        .generated_kind = cc.generated_kind,
        .storage_index = cc.storage_index,
    });
  }

  const SyntaxTree& def_tree = catalog_->definition(col.generated_expression->definition);
  const std::size_t expr_begin = impl_->expressions.size();
  auto inner =
      BindSchemaExpression(def_tree, col.generated_expression->expression, span, &read_target, true,
                           nullptr, nullptr, false, true, true, flag_source);
  if (!inner.has_value()) {
    return std::unexpected(std::move(inner.error()));
  }
  const std::size_t expr_end = impl_->expressions.size();
  // Propagate active ON origin to all expressions created inside the virtual expansion.
  if (flag_source == ExpressionFlagSource::Syntax && active_on_origin_.has_value()) {
    for (std::size_t ei = expr_begin; ei < expr_end; ++ei) {
      impl_->expressions[ei].properties.on_origin = active_on_origin_;
    }
  }

  BoundExpressionId value_expr = *inner;
  if (attach_null_guard) {
    BindExpected<BoundExpressionId> guard_operand = [&]() -> BindExpected<BoundExpressionId> {
      if (!table.without_rowid) {
        return BindRowId(source_id, span, flag_source);
      }
      if (const auto pk = catalog_->primary_key_index(table_id); pk.has_value()) {
        const CatalogIndex& pk_idx = catalog_->index(*pk);
        if (!pk_idx.terms.empty()) {
          if (const auto* pk_col = std::get_if<ColumnId>(&pk_idx.terms.front().target);
              pk_col != nullptr) {
            return BindColumn(BoundSourceColumnId{static_cast<std::uint32_t>(source_column_begin +
                                                                             pk_col->value)},
                              span, flag_source);
          }
        }
      }
      return BindRowId(source_id, span, flag_source);
    }();
    if (!guard_operand.has_value()) {
      return std::unexpected(std::move(guard_operand.error()));
    }
    auto null_lit =
        AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {}, flag_source);
    if (!null_lit.has_value()) {
      return std::unexpected(std::move(null_lit.error()));
    }
    auto bin_coll = InternCollation("BINARY", span);
    if (!bin_coll.has_value()) {
      return std::unexpected(std::move(bin_coll.error()));
    }
    auto is_null_cond = AppendExpression(
        span,
        BoundComparisonExpression{
            .comparison = SqlComparison::Is,
            .affinity = TypeAffinity::None,
            .collation = *bin_coll,
            .left = *guard_operand,
            .right = *null_lit,
        },
        PropagatedExplicitProperties(std::array{*guard_operand, *null_lit}), flag_source);
    if (!is_null_cond.has_value()) {
      return std::unexpected(std::move(is_null_cond.error()));
    }
    auto null_result =
        AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {}, flag_source);
    if (!null_result.has_value()) {
      return std::unexpected(std::move(null_result.error()));
    }
    auto guarded = AppendExpression(
        span, BoundConditionalExpression{.arguments = {*is_null_cond, *null_result, value_expr}},
        PropagatedExplicitProperties(std::array{*is_null_cond, *null_result, value_expr}),
        flag_source);
    if (!guarded.has_value()) {
      return std::unexpected(std::move(guarded.error()));
    }
    value_expr = *guarded;
  }

  auto col_coll = InternOptionalCollation(col.collation_name, span);
  if (!col_coll.has_value()) {
    return std::unexpected(std::move(col_coll.error()));
  }
  const bool check_strict =
      table.strict && col.declared_type.has_value() && !NamesEqual(*col.declared_type, "ANY");
  const BoundAffinityExpression aff_expr{
      .operand = value_expr,
      .affinity = col.affinity,
      .check_strict = check_strict,
      .catalog_table = table_id,
      .catalog_column = col_id,
      .source_column = source_column,
  };
  ExpressionProperties out_props = PropagatedExplicitProperties(std::array{value_expr});
  out_props.affinity = col.affinity;
  out_props.collation = *col_coll;
  out_props.explicit_collation = false;
  return AppendExpression(span, aff_expr, out_props, flag_source);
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
