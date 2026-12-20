#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

struct StatementBinder::SchemaExpressionBinder final {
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

  enum class ResolvedSchemaColumn : std::uint8_t {
    NotFound,
    PushedValue,
    ScheduledVirtual,
  };

  StatementBinder& binder;
  SourceSpan owner_span;
  const BoundMutationTarget* target;
  bool allow_columns;
  std::vector<bool>* references_column;
  bool* references_rowid;
  bool allow_rowid;
  bool require_deterministic;
  bool expand_virtual_columns;
  ExpressionFlagSource virtual_flag_source;
  bool allow_table_qualified;
  std::size_t saved_active_virtuals = 0U;
  std::vector<WorkFrame> work{};
  std::vector<BoundExpressionId> values{};

  [[nodiscard]] BindExpected<std::string> DequoteSchema(const SyntaxTree& tree, SourceSpan span) {
    auto decoded = internal::DequoteSqlToken(binder.SpanText(tree, span));
    if (!decoded.has_value()) {
      return std::unexpected(binder.BinderError(BindErrorCode::InvalidLiteral, owner_span,
                                                "unterminated quoted schema token"));
    }
    return std::move(*decoded);
  }

  [[nodiscard]] BindExpected<ResolvedSchemaColumn> ResolveSchemaColumn(std::string_view name,
                                                                       std::size_t cur_depth);
  [[nodiscard]] BindExpected<void> FinishVirtual(const WorkFrame& frame);
  [[nodiscard]] BindExpected<bool> EnterLeafOrUnary(const WorkFrame& frame,
                                                    const SyntaxTree& cur_tree,
                                                    const Expression& expr);
  [[nodiscard]] BindExpected<void> EnterCompound(const WorkFrame& frame, const SyntaxTree& cur_tree,
                                                 const Expression& expr);
  [[nodiscard]] BindExpected<void> FinishBinary(const BinaryExpression& binary);
  [[nodiscard]] BindExpected<bool> FinishUnaryAndSpecial(const SyntaxTree& cur_tree,
                                                         const Expression& expr);
  [[nodiscard]] BindExpected<void> FinishFunctionCall(const WorkFrame& frame,
                                                      const SyntaxTree& cur_tree,
                                                      const FunctionCallExpression& fn);
  [[nodiscard]] BindExpected<BoundExpressionId> Run(const SyntaxTree& schema_tree,
                                                    ExpressionId root);
};

BindExpected<StatementBinder::SchemaExpressionBinder::ResolvedSchemaColumn>
StatementBinder::SchemaExpressionBinder::ResolveSchemaColumn(std::string_view name,
                                                             std::size_t cur_depth) {
  if (!allow_columns || target == nullptr) {
    return ResolvedSchemaColumn::NotFound;
  }
  for (std::size_t col_idx = 0; col_idx < target->columns.size(); ++col_idx) {
    if (NamesEqual(target->columns[col_idx].name, name)) {
      if (references_column != nullptr && col_idx < references_column->size()) {
        (*references_column)[col_idx] = true;
      }
      const CatalogColumn& catalog_col = binder.catalog_->column(target->table, ColumnId{col_idx});
      const BoundSourceColumnId col_id{
          static_cast<std::uint32_t>(target->check_source_column_begin + col_idx)};
      if (expand_virtual_columns && catalog_col.is_virtual() &&
          target->check_source_id.has_value()) {
        if (!catalog_col.generated_expression.has_value()) {
          return std::unexpected(binder.BinderError(BindErrorCode::InternalInvariant, owner_span,
                                                    "virtual column metadata is incomplete"));
        }
        auto& active_virtuals = binder.EnsureCold().active_virtual_columns;
        for (const auto& [active_tid, active_cid] : active_virtuals) {
          if (active_tid == target->table && active_cid == ColumnId{col_idx}) {
            return std::unexpected(
                binder.BinderError(BindErrorCode::InvalidInput, owner_span,
                                   "generated column loop on \"" + catalog_col.name + "\""));
          }
        }
        ++binder.virtual_expansion_steps_;
        if (cur_depth + 1U > kMaximumExpressionConstructionDepth ||
            binder.virtual_expansion_steps_ > 256U) {
          return std::unexpected(
              binder.BinderError(BindErrorCode::ExpressionDepthExceeded, owner_span,
                                 "virtual generated column expansion depth exceeded"));
        }
        active_virtuals.emplace_back(target->table, ColumnId{col_idx});
        work.push_back(WorkFrame{
            .kind = WorkKind::FinishVirtual,
            .virtual_table = target->table,
            .virtual_column = ColumnId{col_idx},
            .virtual_source_column = col_id,
        });
        const SyntaxTree& def_tree =
            binder.catalog_->definition(catalog_col.generated_expression->definition);
        work.push_back(WorkFrame{
            .kind = WorkKind::Enter,
            .tree = &def_tree,
            .expr_id = catalog_col.generated_expression->expression,
            .depth = cur_depth + 1U,
        });
        return ResolvedSchemaColumn::ScheduledVirtual;
      }
      auto collation = binder.InternCollation(catalog_col.collation_name, owner_span);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      ExpressionProperties props;
      props.affinity = target->columns[col_idx].affinity;
      props.collation = *collation;
      auto expr = binder.AppendExpression(owner_span, BoundColumnExpression{.column = col_id},
                                          props, ExpressionFlagSource::ExplicitProperties);
      if (!expr.has_value()) {
        return std::unexpected(expr.error());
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
    auto expr = binder.AppendExpression(owner_span,
                                        BoundRowIdExpression{.source = *target->check_source_id},
                                        props, ExpressionFlagSource::ExplicitProperties);
    if (!expr.has_value()) {
      return std::unexpected(expr.error());
    }
    values.push_back(*expr);
    return ResolvedSchemaColumn::PushedValue;
  }
  return ResolvedSchemaColumn::NotFound;
}

BindExpected<void> StatementBinder::SchemaExpressionBinder::FinishVirtual(const WorkFrame& frame) {
  if (binder.cold_.has_value() &&
      binder.cold_->active_virtual_columns.size() > saved_active_virtuals) {
    binder.cold_->active_virtual_columns.pop_back();
  }
  if (values.empty()) {
    return std::unexpected(binder.BinderError(BindErrorCode::InternalInvariant, owner_span,
                                              "virtual column evaluation stack underflow"));
  }
  const BoundExpressionId value_expr = values.back();
  values.pop_back();
  const CatalogTable& tbl = binder.catalog_->table(frame.virtual_table);
  const CatalogColumn& col = tbl.columns[frame.virtual_column.value];
  auto col_coll = binder.InternOptionalCollation(col.collation_name, owner_span);
  if (!col_coll.has_value()) {
    return std::unexpected(col_coll.error());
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
  ExpressionProperties out_props = binder.PropagatedExplicitProperties(std::array{value_expr});
  out_props.affinity = col.affinity;
  out_props.collation = *col_coll;
  out_props.explicit_collation = false;
  auto wrapped = binder.AppendExpression(owner_span, aff_expr, out_props, virtual_flag_source);
  if (!wrapped.has_value()) {
    return std::unexpected(wrapped.error());
  }
  values.push_back(*wrapped);
  return {};
}

BindExpected<bool> StatementBinder::SchemaExpressionBinder::EnterLeafOrUnary(
    const WorkFrame& frame, const SyntaxTree& cur_tree, const Expression& expr) {
  if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
    work.push_back(WorkFrame{
        .kind = WorkKind::Enter,
        .tree = &cur_tree,
        .expr_id = paren->inner,
        .depth = frame.depth + 1U,
    });
    return true;
  }
  if (const auto* literal = std::get_if<LiteralExpression>(&expr.payload); literal != nullptr) {
    if (literal->kind == LiteralKind::CurrentDate || literal->kind == LiteralKind::CurrentTime ||
        literal->kind == LiteralKind::CurrentTimestamp) {
      if (require_deterministic) {
        return std::unexpected(
            binder.BinderError(BindErrorCode::InvalidInput, owner_span,
                               "non-deterministic functions prohibited in generated columns"));
      }
      ExpressionProperties props;
      props.has_function_flag = true;
      auto out =
          binder.AppendExpression(owner_span, BoundCurrentTimeExpression{.kind = literal->kind},
                                  props, ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return true;
    }
    const std::string_view token = binder.SpanText(cur_tree, literal->token);
    if (literal->kind == LiteralKind::True || literal->kind == LiteralKind::False) {
      auto col = ResolveSchemaColumn(token, frame.depth);
      if (!col.has_value()) {
        return std::unexpected(col.error());
      }
      if (*col != ResolvedSchemaColumn::NotFound) {
        return true;
      }
      auto out = binder.AppendBooleanConstant(literal->kind == LiteralKind::True, owner_span,
                                              std::nullopt);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return true;
    }
    if (literal->kind == LiteralKind::String && !token.empty() && token.front() == '"') {
      auto decoded = DequoteSchema(cur_tree, literal->token);
      if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
      }
      auto col = ResolveSchemaColumn(*decoded, frame.depth);
      if (!col.has_value()) {
        return std::unexpected(col.error());
      }
      if (*col != ResolvedSchemaColumn::NotFound) {
        return true;
      }
      if (!binder.options_.enable_double_quoted_strings && allow_columns) {
        return std::unexpected(binder.BinderError(BindErrorCode::NoSuchColumn, owner_span,
                                                  "no such column: " + *decoded));
      }
      auto out = binder.AppendExpression(
          owner_span, BoundLiteralExpression{.value = SqlValue::Text(std::move(*decoded))}, {},
          ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return true;
    }
    if (!allow_columns && literal->kind == LiteralKind::String && !IsQuotedToken(token)) {
      auto out = binder.AppendExpression(
          owner_span, BoundLiteralExpression{.value = SqlValue::Text(std::string{token})}, {},
          ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return true;
    }
    auto value = binder.MaterializeLiteralValue(literal->kind, token, owner_span);
    if (!value.has_value()) {
      return std::unexpected(value.error());
    }
    // Do not set numeric_token_kind because schema_tree spans do not index the DML source.
    auto out =
        binder.AppendExpression(owner_span, BoundLiteralExpression{.value = std::move(*value)}, {},
                                ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
  }
  if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
    if (!allow_columns) {
      if (const auto boolean = internal::DefaultBooleanValue(cur_tree, *ident);
          boolean.has_value()) {
        auto out = binder.AppendBooleanConstant(*boolean, owner_span, std::nullopt);
        if (!out.has_value()) {
          return std::unexpected(out.error());
        }
        values.push_back(*out);
        return true;
      }
      return std::unexpected(binder.BinderError(BindErrorCode::InvalidDefault, owner_span,
                                                "default value is not constant"));
    }
    SourceSpan col_span{};
    if (ident->name.parts.size() == 1U) {
      col_span = ident->name.parts.front();
    } else if (allow_table_qualified && target != nullptr && ident->name.parts.size() == 2U) {
      auto qualifier = DequoteSchema(cur_tree, ident->name.parts[0]);
      if (!qualifier.has_value()) {
        return std::unexpected(qualifier.error());
      }
      if (!NamesEqual(*qualifier, target->table_name)) {
        return std::unexpected(
            binder.BinderError(BindErrorCode::NoSuchColumn, owner_span,
                               "no such column: " + *qualifier + "." +
                                   std::string{binder.SpanText(cur_tree, ident->name.parts[1])}));
      }
      col_span = ident->name.parts[1];
    } else {
      return std::unexpected(binder.BinderError(BindErrorCode::NoSuchColumn, owner_span,
                                                "qualified column prohibited in CHECK"));
    }
    auto col_name = DequoteSchema(cur_tree, col_span);
    if (!col_name.has_value()) {
      return std::unexpected(col_name.error());
    }
    auto resolved = ResolveSchemaColumn(*col_name, frame.depth);
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
    }
    if (*resolved != ResolvedSchemaColumn::NotFound) {
      return true;
    }
    const std::string_view raw_tok = binder.SpanText(cur_tree, col_span);
    if (ident->name.parts.size() == 1U && binder.options_.enable_double_quoted_strings &&
        !raw_tok.empty() && raw_tok.front() == '"') {
      auto out = binder.AppendExpression(
          owner_span, BoundLiteralExpression{.value = SqlValue::Text(std::move(*col_name))}, {},
          ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return true;
    }
    if (ident->name.parts.size() == 1U) {
      if (const auto boolean = internal::DefaultBooleanValue(cur_tree, *ident);
          boolean.has_value()) {
        auto out = binder.AppendBooleanConstant(*boolean, owner_span, std::nullopt);
        if (!out.has_value()) {
          return std::unexpected(out.error());
        }
        values.push_back(*out);
        return true;
      }
    }
    return std::unexpected(binder.BinderError(BindErrorCode::NoSuchColumn, owner_span,
                                              "no such column: " + *col_name));
  }
  if (const auto* unary = std::get_if<UnaryExpression>(&expr.payload); unary != nullptr) {
    if (unary->op == UnaryOperator::Negative) {
      if (const LiteralExpression* lit = internal::UnaryNumericLiteral(cur_tree, unary->operand);
          lit != nullptr && (lit->kind == LiteralKind::Integer || lit->kind == LiteralKind::Real)) {
        auto val = binder.MaterializeLiteralValue(lit->kind, binder.SpanText(cur_tree, lit->token),
                                                  owner_span, true);
        if (!val.has_value()) {
          return std::unexpected(val.error());
        }
        auto out =
            binder.AppendExpression(owner_span, BoundLiteralExpression{.value = std::move(*val)},
                                    {}, ExpressionFlagSource::ExplicitProperties);
        if (!out.has_value()) {
          return std::unexpected(out.error());
        }
        values.push_back(*out);
        return true;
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
    return true;
  }
  return false;
}

BindExpected<void> StatementBinder::SchemaExpressionBinder::EnterCompound(
    const WorkFrame& frame, const SyntaxTree& cur_tree, const Expression& expr) {
  if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload); binary != nullptr) {
    if (IsUnsupportedSchemaBinaryOp(binary->op)) {
      const std::string_view fn_name =
          (binary->op == BinaryOperator::Regexp || binary->op == BinaryOperator::NotRegexp)
              ? "regexp"
              : "match";
      return std::unexpected(binder.NoSuchFunction(owner_span, fn_name).error());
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
    return {};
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
    return {};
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
    return {};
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
    return {};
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
    return {};
  }
  if (const auto* case_expr = std::get_if<CaseExpression>(&expr.payload); case_expr != nullptr) {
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
    return {};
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
    return {};
  }
  if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
    if (fn->distinct || !fn->order_by.empty() || fn->filter.has_value() || fn->over.has_value() ||
        fn->name.parts.size() != 1U) {
      return std::unexpected(binder.BinderError(BindErrorCode::InvalidInput, owner_span,
                                                "unsupported function in schema expr"));
    }
    auto fn_name = DequoteSchema(cur_tree, fn->name.parts.front());
    if (!fn_name.has_value()) {
      return std::unexpected(fn_name.error());
    }
    if (NamesEqual(*fn_name, "likelihood")) {
      if (fn->arguments.size() != 2U) {
        return std::unexpected(binder.WrongArity(owner_span, *fn_name).error());
      }
      auto prob = ParseSchemaLikelihoodProbability(binder.error_slot(), cur_tree, fn->arguments[1],
                                                   owner_span);
      if (!prob.has_value()) {
        return std::unexpected(prob.error());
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
      return {};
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
    return {};
  }
  return std::unexpected(
      binder.BinderError(BindErrorCode::InvalidInput, owner_span, "unsupported schema expression"));
}

BindExpected<void> StatementBinder::SchemaExpressionBinder::FinishBinary(
    const BinaryExpression& binary_ref) {
  const BinaryExpression* const binary = &binary_ref;
  std::optional<BoundExpressionId> escape;
  if (binary->escape.has_value()) {
    escape = values.back();
    values.pop_back();
  }
  const BoundExpressionId right = values.back();
  values.pop_back();
  const BoundExpressionId left = values.back();
  values.pop_back();
  if (binary->op == BinaryOperator::JsonExtract || binary->op == BinaryOperator::JsonExtractText) {
    const std::string_view fn_name = binary->op == BinaryOperator::JsonExtractText ? "->>" : "->";
    auto resolved = binder.environment_.functions().Resolve(fn_name, 2U);
    if (!resolved.has_value()) {
      return std::unexpected(binder.BinderError(BindErrorCode::NoSuchFunction, owner_span,
                                                std::string{resolved.error().message()}));
    }
    if (require_deterministic && !(**resolved).is_deterministic()) {
      return std::unexpected(
          binder.BinderError(BindErrorCode::InvalidInput, owner_span,
                             "non-deterministic functions prohibited in schema expression"));
    }
    auto fn_id = binder.InternFunction(**resolved, owner_span);
    if (!fn_id.has_value()) {
      return std::unexpected(fn_id.error());
    }
    auto coll = binder.InternCollation("BINARY", owner_span);
    if (!coll.has_value()) {
      return std::unexpected(coll.error());
    }
    auto call =
        binder.AppendExpression(owner_span,
                                BoundScalarCallExpression{
                                    .function = *fn_id,
                                    .collation = *coll,
                                    .arguments = {left, right},
                                },
                                binder.PropagatedExplicitProperties(std::array{left, right}),
                                ExpressionFlagSource::ExplicitProperties);
    if (!call.has_value()) {
      return std::unexpected(call.error());
    }
    values.push_back(*call);
    return {};
  }
  if (binary->op == BinaryOperator::Like || binary->op == BinaryOperator::NotLike ||
      binary->op == BinaryOperator::Glob || binary->op == BinaryOperator::NotGlob) {
    const bool is_glob =
        binary->op == BinaryOperator::Glob || binary->op == BinaryOperator::NotGlob;
    const bool negated =
        binary->op == BinaryOperator::NotLike || binary->op == BinaryOperator::NotGlob;
    const std::size_t arity = (!is_glob && escape.has_value()) ? 3U : 2U;
    auto resolved = binder.environment_.functions().Resolve(is_glob ? "glob" : "like", arity);
    if (!resolved.has_value()) {
      return std::unexpected(binder.BinderError(BindErrorCode::NoSuchFunction, owner_span,
                                                std::string{resolved.error().message()}));
    }
    if (require_deterministic && !(**resolved).is_deterministic()) {
      return std::unexpected(
          binder.BinderError(BindErrorCode::InvalidInput, owner_span,
                             "non-deterministic functions prohibited in schema expression"));
    }
    auto fn_id = binder.InternFunction(**resolved, owner_span);
    if (!fn_id.has_value()) {
      return std::unexpected(fn_id.error());
    }
    auto coll = binder.InternCollation("BINARY", owner_span);
    if (!coll.has_value()) {
      return std::unexpected(coll.error());
    }
    std::vector<BoundExpressionId> call_args = {right, left};
    ExpressionProperties props = binder.PropagatedExplicitProperties(std::array{left, right});
    if (arity == 3U && escape.has_value()) {
      call_args.push_back(*escape);
      props = binder.PropagatedExplicitProperties(std::array{left, right, *escape});
    }
    auto call = binder.AppendExpression(owner_span,
                                        BoundScalarCallExpression{
                                            .function = *fn_id,
                                            .collation = *coll,
                                            .arguments = std::move(call_args),
                                        },
                                        props, ExpressionFlagSource::ExplicitProperties);
    if (!call.has_value()) {
      return std::unexpected(call.error());
    }
    if (!negated) {
      values.push_back(*call);
      return {};
    }
    auto neg = binder.AppendBoundUnary(BoundUnaryOperation::LogicalNot, *call, owner_span,
                                       ConstructionProperties{});
    if (!neg.has_value()) {
      return std::unexpected(neg.error());
    }
    values.push_back(*neg);
    return {};
  }
  if (binary->op == BinaryOperator::Is || binary->op == BinaryOperator::IsNot) {
    if (const std::optional<bool> truth = binder.TruthLiteral(right); truth.has_value()) {
      auto out = binder.AppendExpression(
          owner_span,
          BoundTruthTestExpression{
              .operand = left,
              .expected = *truth ? BoundTruthValue::True : BoundTruthValue::False,
              .negated = binary->op == BinaryOperator::IsNot,
          },
          binder.PropagatedExplicitProperties(std::array{left, right}),
          ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return {};
    }
    if (binder.IsDirectNullLiteral(right)) {
      auto coll = binder.InternCollation("BINARY", owner_span);
      if (!coll.has_value()) {
        return std::unexpected(coll.error());
      }
      auto out =
          binder.AppendExpression(owner_span,
                                  BoundComparisonExpression{
                                      .comparison = ToSqlComparison(binary->op),
                                      .affinity = TypeAffinity::None,
                                      .collation = *coll,
                                      .left = left,
                                      .right = right,
                                  },
                                  binder.PropagatedExplicitProperties(std::array{left, right}),
                                  ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return {};
    }
  }
  BindExpected<BoundExpressionId> out =
      IsComparisonOperation(binary->op)
          ? binder.AppendBoundComparison(ToSqlComparison(binary->op), left, right, owner_span,
                                         ConstructionProperties{})
          : binder.AppendBoundBinary(ToBoundBinary(binary->op), left, right, owner_span,
                                     ConstructionProperties{});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  values.push_back(*out);
  return {};
}

BindExpected<bool> StatementBinder::SchemaExpressionBinder::FinishUnaryAndSpecial(
    const SyntaxTree& cur_tree, const Expression& expr) {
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
    auto out = binder.AppendBoundUnary(op, operand, owner_span, ConstructionProperties{});
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
  }
  if (const auto* collate = std::get_if<CollateExpression>(&expr.payload); collate != nullptr) {
    const BoundExpressionId operand = values.back();
    values.pop_back();
    auto name = DequoteSchema(cur_tree, collate->collation);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    auto coll = binder.InternCollation(*name, owner_span);
    if (!coll.has_value()) {
      return std::unexpected(coll.error());
    }
    ExpressionProperties props = binder.Properties(operand);
    props.collation = *coll;
    props.explicit_collation = true;
    auto out = binder.AppendExpression(
        owner_span, BoundCollateExpression{.operand = operand, .collation = *coll}, props,
        ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
  }
  if (const auto* cast = std::get_if<CastExpression>(&expr.payload); cast != nullptr) {
    const BoundExpressionId operand = values.back();
    values.pop_back();
    const TypeAffinity affinity = DetermineTypeAffinity(binder.SpanText(cur_tree, cast->type_name));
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
    const ExpressionProperties operand_props = binder.Properties(operand);
    ExpressionProperties props = binder.PropagatedExplicitProperties(std::array{operand});
    props.affinity = affinity;
    props.collation = operand_props.collation;
    props.explicit_collation = operand_props.explicit_collation;
    auto out = binder.AppendExpression(
        owner_span, BoundCastExpression{.operand = operand, .target = cast_target}, props,
        ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
  }
  if (const auto* null_test = std::get_if<NullTestExpression>(&expr.payload);
      null_test != nullptr) {
    const BoundExpressionId operand = values.back();
    values.pop_back();
    auto null_lit = binder.AppendExpression(owner_span, BoundLiteralExpression{.value = SqlValue{}},
                                            {}, ExpressionFlagSource::ExplicitProperties);
    if (!null_lit.has_value()) {
      return std::unexpected(null_lit.error());
    }
    auto coll = binder.InternCollation("BINARY", owner_span);
    if (!coll.has_value()) {
      return std::unexpected(coll.error());
    }
    auto out = binder.AppendExpression(
        owner_span,
        BoundComparisonExpression{
            .comparison = null_test->negated ? SqlComparison::IsNot : SqlComparison::Is,
            .affinity = TypeAffinity::None,
            .collation = *coll,
            .left = operand,
            .right = *null_lit,
        },
        binder.PropagatedExplicitProperties(std::array{operand, *null_lit}),
        ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
  }
  if (const auto* between = std::get_if<BetweenExpression>(&expr.payload); between != nullptr) {
    const BoundExpressionId high = values.back();
    values.pop_back();
    const BoundExpressionId low = values.back();
    values.pop_back();
    const BoundExpressionId operand = values.back();
    values.pop_back();
    auto low_collation = binder.SelectComparisonCollation(std::array{operand, low}, owner_span);
    if (!low_collation.has_value()) {
      return std::unexpected(low_collation.error());
    }
    auto high_collation = binder.SelectComparisonCollation(std::array{operand, high}, owner_span);
    if (!high_collation.has_value()) {
      return std::unexpected(high_collation.error());
    }
    auto out = binder.AppendExpression(
        owner_span,
        BoundBetweenExpression{
            .operand = operand,
            .low = low,
            .high = high,
            .low_affinity = SelectComparisonAffinity(binder.Properties(operand).affinity,
                                                     binder.Properties(low).affinity),
            .low_collation = *low_collation,
            .high_affinity = SelectComparisonAffinity(binder.Properties(operand).affinity,
                                                      binder.Properties(high).affinity),
            .high_collation = *high_collation,
            .negated = between->negated,
        },
        binder.PropagatedExplicitProperties(std::array{operand, low, high}),
        ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
  }
  if (const auto* case_expr = std::get_if<CaseExpression>(&expr.payload); case_expr != nullptr) {
    const std::size_t count = (case_expr->base.has_value() ? 1U : 0U) +
                              case_expr->branches.size() * 2U +
                              (case_expr->else_expression.has_value() ? 1U : 0U);
    const std::size_t first = values.size() - count;
    std::vector<BoundExpressionId> children(values.begin() + static_cast<std::ptrdiff_t>(first),
                                            values.end());
    values.erase(values.begin() + static_cast<std::ptrdiff_t>(first), values.end());
    const ExpressionProperties props = binder.PropagatedExplicitProperties(children);
    if (!case_expr->base.has_value()) {
      auto out = binder.AppendExpression(
          owner_span, BoundConditionalExpression{.arguments = std::move(children)}, props,
          ExpressionFlagSource::ExplicitProperties);
      if (!out.has_value()) {
        return std::unexpected(out.error());
      }
      values.push_back(*out);
      return true;
    }
    const BoundExpressionId base = children.front();
    std::vector<BoundCaseBranch> branches;
    branches.reserve(case_expr->branches.size());
    for (std::size_t idx = 0; idx < case_expr->branches.size(); ++idx) {
      const BoundExpressionId when = children[1U + idx * 2U];
      const BoundExpressionId then = children[1U + idx * 2U + 1U];
      auto coll = binder.SelectComparisonCollation(std::array{base, when}, owner_span);
      if (!coll.has_value()) {
        return std::unexpected(coll.error());
      }
      branches.push_back(BoundCaseBranch{
          .when = when,
          .then = then,
          .affinity = SelectComparisonAffinity(binder.Properties(base).affinity,
                                               binder.Properties(when).affinity),
          .collation = *coll,
      });
    }
    std::optional<BoundExpressionId> else_expr;
    if (case_expr->else_expression.has_value()) {
      else_expr = children.back();
    }
    auto out = binder.AppendExpression(owner_span,
                                       BoundCaseExpression{
                                           .base = base,
                                           .branches = std::move(branches),
                                           .else_expression = else_expr,
                                       },
                                       props, ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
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
    auto out = binder.FinishInBinding(*in_expr, owner_span, form, operand, std::move(vals));
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return true;
  }
  return false;
}

BindExpected<void> StatementBinder::SchemaExpressionBinder::FinishFunctionCall(
    const WorkFrame& frame, const SyntaxTree& cur_tree, const FunctionCallExpression& fn_ref) {
  const FunctionCallExpression* const fn = &fn_ref;
  auto fn_name = DequoteSchema(cur_tree, fn->name.parts.front());
  if (!fn_name.has_value()) {
    return std::unexpected(fn_name.error());
  }
  if (NamesEqual(*fn_name, "likelihood")) {
    const BoundExpressionId arg0 = values.back();
    values.pop_back();
    ExpressionProperties props = binder.PropagatedExplicitProperties(std::array{arg0});
    props.has_function_flag = true;
    auto out = binder.AppendExpression(owner_span,
                                       BoundLikelihoodExpression{
                                           .operand = arg0,
                                           .probability = frame.likelihood_prob,
                                       },
                                       props, ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return {};
  }
  const std::size_t arg_count = fn->arguments.size();
  const std::size_t first = values.size() - arg_count;
  std::vector<BoundExpressionId> args(values.begin() + static_cast<std::ptrdiff_t>(first),
                                      values.end());
  values.erase(values.begin() + static_cast<std::ptrdiff_t>(first), values.end());
  ExpressionProperties props = binder.PropagatedExplicitProperties(args);
  props.has_function_flag = true;
  if (NamesEqual(*fn_name, "coalesce") || NamesEqual(*fn_name, "ifnull")) {
    const bool is_ifnull = NamesEqual(*fn_name, "ifnull");
    if ((is_ifnull && args.size() != 2U) || (!is_ifnull && args.size() < 2U)) {
      return std::unexpected(binder.WrongArity(owner_span, *fn_name).error());
    }
    auto out =
        binder.AppendExpression(owner_span, BoundCoalesceExpression{.arguments = std::move(args)},
                                props, ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return {};
  }
  if (NamesEqual(*fn_name, "iif") || NamesEqual(*fn_name, "if")) {
    if (args.size() < 2U) {
      return std::unexpected(binder.WrongArity(owner_span, *fn_name).error());
    }
    auto out = binder.AppendExpression(owner_span,
                                       BoundConditionalExpression{.arguments = std::move(args)},
                                       props, ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return {};
  }
  if (NamesEqual(*fn_name, "likely") || NamesEqual(*fn_name, "unlikely")) {
    if (args.size() != 1U) {
      return std::unexpected(binder.WrongArity(owner_span, *fn_name).error());
    }
    auto out =
        binder.AppendExpression(owner_span,
                                BoundLikelihoodExpression{
                                    .operand = args.front(),
                                    .probability = NamesEqual(*fn_name, "likely") ? 0.9375 : 0.0625,
                                },
                                props, ExpressionFlagSource::ExplicitProperties);
    if (!out.has_value()) {
      return std::unexpected(out.error());
    }
    values.push_back(*out);
    return {};
  }
  auto resolved = binder.environment_.functions().Resolve(*fn_name, args.size());
  if (!resolved.has_value()) {
    if (binder.FunctionNameExists(*fn_name)) {
      return std::unexpected(binder.WrongArity(owner_span, *fn_name).error());
    }
    return std::unexpected(binder.NoSuchFunction(owner_span, *fn_name).error());
  }
  if (require_deterministic && !(**resolved).is_deterministic()) {
    return std::unexpected(
        binder.BinderError(BindErrorCode::InvalidInput, owner_span,
                           "non-deterministic functions prohibited in generated columns"));
  }
  auto fn_id = binder.InternFunction(**resolved, owner_span);
  if (!fn_id.has_value()) {
    return std::unexpected(fn_id.error());
  }
  auto coll = (**resolved).uses_collation() ? binder.SelectFunctionCollation(args, owner_span)
                                            : binder.InternCollation("BINARY", owner_span);
  if (!coll.has_value()) {
    return std::unexpected(coll.error());
  }
  auto out = binder.AppendExpression(owner_span,
                                     BoundScalarCallExpression{
                                         .function = *fn_id,
                                         .collation = *coll,
                                         .arguments = std::move(args),
                                     },
                                     props, ExpressionFlagSource::ExplicitProperties);
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  values.push_back(*out);
  return {};
}

BindExpected<BoundExpressionId> StatementBinder::SchemaExpressionBinder::Run(
    const SyntaxTree& schema_tree, ExpressionId root) {
  saved_active_virtuals =
      binder.cold_.has_value() ? binder.cold_->active_virtual_columns.size() : 0U;
  struct RestoreActiveVirtuals {
    StatementBinder& binder;
    std::size_t saved_size;
    ~RestoreActiveVirtuals() {
      if (binder.cold_.has_value()) {
        while (binder.cold_->active_virtual_columns.size() > saved_size) {
          binder.cold_->active_virtual_columns.pop_back();
        }
      }
    }
  };
  const RestoreActiveVirtuals active_guard{
      .binder = binder,
      .saved_size = saved_active_virtuals,
  };

  work.reserve(32U);
  values.reserve(32U);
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
      if (auto finished = FinishVirtual(frame); !finished.has_value()) {
        return std::unexpected(finished.error());
      }
      continue;
    }

    const SyntaxTree& cur_tree = *frame.tree;
    const Expression& expr = cur_tree.expression(frame.expr_id);

    if (frame.kind == WorkKind::Enter) {
      if (frame.depth > kMaximumExpressionConstructionDepth) {
        return std::unexpected(binder.BinderError(BindErrorCode::ExpressionDepthExceeded,
                                                  owner_span, "schema expression depth exceeded"));
      }
      auto handled = EnterLeafOrUnary(frame, cur_tree, expr);
      if (!handled.has_value()) {
        return std::unexpected(handled.error());
      }
      if (!*handled) {
        if (auto entered = EnterCompound(frame, cur_tree, expr); !entered.has_value()) {
          return std::unexpected(entered.error());
        }
      }
      continue;
    }

    // WorkKind::Finish
    if (const auto* binary = std::get_if<BinaryExpression>(&expr.payload); binary != nullptr) {
      if (auto done = FinishBinary(*binary); !done.has_value()) {
        return std::unexpected(done.error());
      }
      continue;
    }
    if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
      if (auto done = FinishFunctionCall(frame, cur_tree, *fn); !done.has_value()) {
        return std::unexpected(done.error());
      }
      continue;
    }
    auto special = FinishUnaryAndSpecial(cur_tree, expr);
    if (!special.has_value()) {
      return std::unexpected(special.error());
    }
    if (!*special) {
      return std::unexpected(binder.BinderError(BindErrorCode::InvalidInput, owner_span,
                                                "unsupported schema expression"));
    }
  }
  if (values.size() != 1U) {
    return std::unexpected(
        binder.BinderError(BindErrorCode::InternalInvariant, owner_span,
                           "schema expression binding did not produce a single value"));
  }
  return values.back();
}

BindExpected<BoundExpressionId> StatementBinder::BindSchemaExpression(
    const SyntaxTree& schema_tree, ExpressionId root, SourceSpan owner_span,
    const BoundMutationTarget* target, bool allow_columns, std::vector<bool>* references_column,
    bool* references_rowid, bool allow_rowid, bool require_deterministic,
    bool expand_virtual_columns, ExpressionFlagSource virtual_flag_source,
    bool allow_table_qualified) {
  SchemaExpressionBinder helper{
      .binder = *this,
      .owner_span = owner_span,
      .target = target,
      .allow_columns = allow_columns,
      .references_column = references_column,
      .references_rowid = references_rowid,
      .allow_rowid = allow_rowid,
      .require_deterministic = require_deterministic,
      .expand_virtual_columns = expand_virtual_columns,
      .virtual_flag_source = virtual_flag_source,
      .allow_table_qualified = allow_table_qualified,
  };
  return helper.Run(schema_tree, root);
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
  auto& active_virtuals = EnsureCold().active_virtual_columns;
  for (const auto& [active_tid, active_cid] : active_virtuals) {
    if (active_tid == table_id && active_cid == col_id) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                         "generated column loop on \"" + col.name + "\""));
    }
  }
  const bool top_level_virtual = active_virtuals.empty();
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
  active_virtuals.emplace_back(table_id, col_id);
  const PopActiveVirtual pop_guard{
      .stack = active_virtuals,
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
    return std::unexpected(inner.error());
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
      return std::unexpected(guard_operand.error());
    }
    auto null_lit =
        AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {}, flag_source);
    if (!null_lit.has_value()) {
      return std::unexpected(null_lit.error());
    }
    auto bin_coll = InternCollation("BINARY", span);
    if (!bin_coll.has_value()) {
      return std::unexpected(bin_coll.error());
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
      return std::unexpected(is_null_cond.error());
    }
    auto null_result =
        AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {}, flag_source);
    if (!null_result.has_value()) {
      return std::unexpected(null_result.error());
    }
    auto guarded = AppendExpression(
        span, BoundConditionalExpression{.arguments = {*is_null_cond, *null_result, value_expr}},
        PropagatedExplicitProperties(std::array{*is_null_cond, *null_result, value_expr}),
        flag_source);
    if (!guarded.has_value()) {
      return std::unexpected(guarded.error());
    }
    value_expr = *guarded;
  }

  auto col_coll = InternOptionalCollation(col.collation_name, span);
  if (!col_coll.has_value()) {
    return std::unexpected(col_coll.error());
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

}  // namespace modern_sqlite::binder_detail
