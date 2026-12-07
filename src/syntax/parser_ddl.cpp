#include "parser_internal.hpp"

namespace modern_sqlite::syntax_detail {

StatementResult Parser::ParseCreateView(Token create_keyword, bool temporary) {
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  std::vector<SourceSpan> columns;
  if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    while (true) {
      if (columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult column = ParseNameToken(NameClass::kNm);
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      columns.push_back(column->span);
      if (ConsumeIf(TokenKind::kComma)) {
        continue;
      }
      TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
      if (!right.has_value()) {
        return std::unexpected(right.error());
      }
      break;
    }
  }
  TokenResult as_keyword = Expect(TokenKind::kAs, ParseExpectation::kStatement);
  if (!as_keyword.has_value()) {
    return std::unexpected(as_keyword.error());
  }
  auto select = ParseSelectQuery(true);
  if (!select.has_value()) {
    return std::unexpected(select.error());
  }
  const ByteOffset end = select->span.end();
  const SelectQueryId query_id{select_queries_.size()};
  select_queries_.push_back(std::move(*select));
  return CreateViewStatement{
      .span = MakeSpan(create_keyword.span.begin(), end),
      .temporary = temporary,
      .if_not_exists = *if_not_exists,
      .name = std::move(*name),
      .columns = std::move(columns),
      .query = query_id,
  };
}

StatementResult Parser::ParseCreateTrigger(Token create_keyword, bool temporary) {
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  TriggerTiming timing = TriggerTiming::kBefore;
  if (ConsumeIf(TokenKind::kBefore)) {
    timing = TriggerTiming::kBefore;
  } else if (ConsumeIf(TokenKind::kAfter)) {
    timing = TriggerTiming::kAfter;
  } else if (ConsumeIf(TokenKind::kInstead)) {
    TokenResult of_keyword = Expect(TokenKind::kOf, ParseExpectation::kStatement);
    if (!of_keyword.has_value()) {
      return std::unexpected(of_keyword.error());
    }
    timing = TriggerTiming::kInsteadOf;
  }
  TriggerEvent event = TriggerEvent::kInsert;
  std::vector<SourceSpan> update_columns;
  if (ConsumeIf(TokenKind::kInsert)) {
    event = TriggerEvent::kInsert;
  } else if (ConsumeIf(TokenKind::kDelete)) {
    event = TriggerEvent::kDelete;
  } else if (ConsumeIf(TokenKind::kUpdate)) {
    event = TriggerEvent::kUpdate;
    if (ConsumeIf(TokenKind::kOf)) {
      while (true) {
        if (update_columns.size() >= options_.maximum_columns) {
          return std::unexpected(ResourceLimit(Peek()));
        }
        TokenResult column = ParseNameToken(NameClass::kNm);
        if (!column.has_value()) {
          return std::unexpected(column.error());
        }
        update_columns.push_back(column->span);
        if (!ConsumeIf(TokenKind::kComma)) {
          break;
        }
      }
    }
  } else {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
  }
  TokenResult on_keyword = Expect(TokenKind::kOn, ParseExpectation::kStatement);
  if (!on_keyword.has_value()) {
    return std::unexpected(on_keyword.error());
  }
  auto target = ParseQualifiedName(2U, NameClass::kNm);
  if (!target.has_value()) {
    return std::unexpected(target.error());
  }
  bool for_each_row = false;
  if (ConsumeIf(TokenKind::kFor)) {
    TokenResult each_keyword = Expect(TokenKind::kEach, ParseExpectation::kStatement);
    if (!each_keyword.has_value()) {
      return std::unexpected(each_keyword.error());
    }
    TokenResult row_keyword = Expect(TokenKind::kRow, ParseExpectation::kStatement);
    if (!row_keyword.has_value()) {
      return std::unexpected(row_keyword.error());
    }
    for_each_row = true;
  }
  std::optional<ExpressionId> when_expr;
  if (ConsumeIf(TokenKind::kWhen)) {
    ExpressionResult parsed_when = ParseGeneralExpression();
    if (!parsed_when.has_value()) {
      return std::unexpected(parsed_when.error());
    }
    when_expr = *parsed_when;
  }
  TokenResult begin_keyword = Expect(TokenKind::kBegin, ParseExpectation::kStatement);
  if (!begin_keyword.has_value()) {
    return std::unexpected(begin_keyword.error());
  }
  std::vector<TriggerBodyStatement> body;
  while (Peek().kind != TokenKind::kEnd) {
    const Token stmt_token = Peek();
    if (stmt_token.kind == TokenKind::kIllegal) {
      return std::unexpected(IllegalToken(stmt_token));
    }
    std::optional<WithClause> with_clause;
    if (stmt_token.kind == TokenKind::kWith) {
      auto parsed_with = ParseWithClause();
      if (!parsed_with.has_value()) {
        return std::unexpected(parsed_with.error());
      }
      with_clause = std::move(*parsed_with);
    }
    const Token next = Peek();
    if (next.kind == TokenKind::kSelect || next.kind == TokenKind::kValues) {
      SelectQueryResult query = with_clause.has_value()
                                    ? ParseSelectQueryWithClause(std::move(*with_clause))
                                    : ParseSelectQuery(false);
      if (!query.has_value()) {
        return std::unexpected(query.error());
      }
      const SelectQueryId query_id{select_queries_.size()};
      select_queries_.push_back(std::move(*query));
      body.emplace_back(query_id);
    } else if (next.kind == TokenKind::kInsert || next.kind == TokenKind::kReplace) {
      StatementResult stmt = ParseInsert(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<InsertStatement>(std::move(*stmt)));
    } else if (next.kind == TokenKind::kUpdate) {
      StatementResult stmt = ParseUpdate(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<UpdateStatement>(std::move(*stmt)));
    } else if (next.kind == TokenKind::kDelete) {
      StatementResult stmt = ParseDelete(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<DeleteStatement>(std::move(*stmt)));
    } else {
      return std::unexpected(Unexpected(next, ParseExpectation::kStatement));
    }
    TokenResult semi = Expect(TokenKind::kSemicolon, ParseExpectation::kStatement);
    if (!semi.has_value()) {
      return std::unexpected(semi.error());
    }
  }
  if (body.empty()) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
  }
  TokenResult end_keyword = Expect(TokenKind::kEnd, ParseExpectation::kStatement);
  if (!end_keyword.has_value()) {
    return std::unexpected(end_keyword.error());
  }
  return CreateTriggerStatement{
      .span = MakeSpan(create_keyword.span.begin(), end_keyword->span.end()),
      .temporary = temporary,
      .if_not_exists = *if_not_exists,
      .name = std::move(*name),
      .timing = timing,
      .event = event,
      .update_columns = std::move(update_columns),
      .target = std::move(*target),
      .for_each_row = for_each_row,
      .when = when_expr,
      .body = std::move(body),
  };
}

std::expected<bool, ParseError> Parser::ParseIfExists() {
  if (!ConsumeIf(TokenKind::kIf)) {
    return false;
  }
  TokenResult exists = Expect(TokenKind::kExists, ParseExpectation::kStatement);
  if (!exists.has_value()) {
    return std::unexpected(exists.error());
  }
  return true;
}

StatementResult Parser::ParseDrop() {
  const Token drop_keyword = Consume();
  const Token kind_token = Peek();
  DropObjectKind kind = DropObjectKind::kView;
  if (kind_token.kind == TokenKind::kTable) {
    static_cast<void>(Consume());
    kind = DropObjectKind::kTable;
  } else if (kind_token.kind == TokenKind::kIndex) {
    static_cast<void>(Consume());
    kind = DropObjectKind::kIndex;
  } else if (kind_token.kind == TokenKind::kView) {
    static_cast<void>(Consume());
    kind = DropObjectKind::kView;
  } else if (kind_token.kind == TokenKind::kTrigger) {
    static_cast<void>(Consume());
    kind = DropObjectKind::kTrigger;
  } else {
    return std::unexpected(Unexpected(kind_token, ParseExpectation::kStatement));
  }
  auto if_exists = ParseIfExists();
  if (!if_exists.has_value()) {
    return std::unexpected(if_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  const ByteOffset end = name->span.end();
  return DropStatement{
      .span = MakeSpan(drop_keyword.span.begin(), end),
      .kind = kind,
      .if_exists = *if_exists,
      .name = std::move(*name),
  };
}

StatementResult Parser::ParseReindex() {
  const Token keyword = Consume();
  std::optional<QualifiedName> target;
  ByteOffset end = keyword.span.end();
  if (Peek().kind != TokenKind::kSemicolon && Peek().kind != TokenKind::kEndOfInput) {
    auto parsed = ParseQualifiedName(2U, NameClass::kNm);
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    end = parsed->span.end();
    target = std::move(*parsed);
  }
  return Statement{ReindexStatement{
      .span = MakeSpan(keyword.span.begin(), end),
      .target = std::move(target),
  }};
}

StatementResult Parser::ParsePragma() {
  const Token pragma_keyword = Consume();
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  const auto parse_pragma_value = [this]() -> std::expected<SourceSpan, ParseError> {
    const Token first = Peek();
    if (first.kind == TokenKind::kPlus || first.kind == TokenKind::kMinus) {
      static_cast<void>(Consume());
      const Token num = Peek();
      if (num.kind != TokenKind::kInteger && num.kind != TokenKind::kFloat &&
          num.kind != TokenKind::kQuotedNumber) {
        return std::unexpected(Unexpected(num, ParseExpectation::kExpression));
      }
      static_cast<void>(Consume());
      return MakeSpan(first.span.begin(), num.span.end());
    }
    if (first.kind == TokenKind::kInteger || first.kind == TokenKind::kFloat ||
        first.kind == TokenKind::kQuotedNumber || first.kind == TokenKind::kString ||
        first.kind == TokenKind::kIdentifier || IsKeyword(first.kind) ||
        IsNameToken(first.kind, NameClass::kNm)) {
      static_cast<void>(Consume());
      return first.span;
    }
    return std::unexpected(Unexpected(first, ParseExpectation::kExpression));
  };
  std::optional<SourceSpan> value;
  bool has_value = false;
  bool is_call_syntax = false;
  ByteOffset end = name->span.end();
  if (ConsumeIf(TokenKind::kEquality)) {
    auto parsed = parse_pragma_value();
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    value = *parsed;
    has_value = true;
    end = parsed->end();
  } else if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    auto parsed = parse_pragma_value();
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    value = *parsed;
    has_value = true;
    is_call_syntax = true;
    end = right->span.end();
  }
  return PragmaStatement{
      .span = MakeSpan(pragma_keyword.span.begin(), end),
      .name = std::move(*name),
      .value = value,
      .has_value = has_value,
      .is_call_syntax = is_call_syntax,
  };
}

StatementResult Parser::ParseAlter() {
  const Token alter_keyword = Consume();
  TokenResult table_keyword = Expect(TokenKind::kTable, ParseExpectation::kStatement);
  if (!table_keyword.has_value()) {
    return std::unexpected(table_keyword.error());
  }
  auto table_name = ParseQualifiedName(2U, NameClass::kNm);
  if (!table_name.has_value()) {
    return std::unexpected(table_name.error());
  }
  if (ConsumeIf(TokenKind::kRename)) {
    if (ConsumeIf(TokenKind::kTo)) {
      TokenResult new_name = ParseNameToken(NameClass::kNm);
      if (!new_name.has_value()) {
        return std::unexpected(new_name.error());
      }
      return Statement{AlterTableStatement{
          .span = MakeSpan(alter_keyword.span.begin(), new_name->span.end()),
          .table = std::move(*table_name),
          .action = AlterTableRenameTable{.new_name = new_name->span},
      }};
    }
    static_cast<void>(ConsumeIf(TokenKind::kColumnKeyword));
    TokenResult old_name = ParseNameToken(NameClass::kNm);
    if (!old_name.has_value()) {
      return std::unexpected(old_name.error());
    }
    TokenResult to_keyword = Expect(TokenKind::kTo, ParseExpectation::kStatement);
    if (!to_keyword.has_value()) {
      return std::unexpected(to_keyword.error());
    }
    TokenResult new_name = ParseNameToken(NameClass::kNm);
    if (!new_name.has_value()) {
      return std::unexpected(new_name.error());
    }
    return Statement{AlterTableStatement{
        .span = MakeSpan(alter_keyword.span.begin(), new_name->span.end()),
        .table = std::move(*table_name),
        .action = AlterTableRenameColumn{.old_name = old_name->span, .new_name = new_name->span},
    }};
  }
  if (ConsumeIf(TokenKind::kAdd)) {
    if (Peek().kind == TokenKind::kConstraint || Peek().kind == TokenKind::kCheck) {
      return std::unexpected(Unsupported(Peek()));
    }
    static_cast<void>(ConsumeIf(TokenKind::kColumnKeyword));
    auto column = ParseColumnDefinition();
    if (!column.has_value()) {
      return std::unexpected(column.error());
    }
    const ByteOffset end = column->span.end();
    return Statement{AlterTableStatement{
        .span = MakeSpan(alter_keyword.span.begin(), end),
        .table = std::move(*table_name),
        .action = AlterTableAddColumn{.column = std::move(*column)},
    }};
  }
  if (ConsumeIf(TokenKind::kDrop)) {
    if (Peek().kind == TokenKind::kConstraint) {
      return std::unexpected(Unsupported(Peek()));
    }
    static_cast<void>(ConsumeIf(TokenKind::kColumnKeyword));
    TokenResult col_name = ParseNameToken(NameClass::kNm);
    if (!col_name.has_value()) {
      return std::unexpected(col_name.error());
    }
    return Statement{AlterTableStatement{
        .span = MakeSpan(alter_keyword.span.begin(), col_name->span.end()),
        .table = std::move(*table_name),
        .action = AlterTableDropColumn{.column_name = col_name->span},
    }};
  }
  if (Peek().kind == TokenKind::kAlter) {
    return std::unexpected(Unsupported(Peek()));
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
}

StatementResult Parser::ParseCreate() {
  const Token create_keyword = Consume();
  bool temporary = false;
  if (ConsumeIf(TokenKind::kTemp)) {
    temporary = true;
  }
  if (ConsumeIf(TokenKind::kTable)) {
    return ParseCreateTable(create_keyword, temporary);
  }
  if (ConsumeIf(TokenKind::kView)) {
    return ParseCreateView(create_keyword, temporary);
  }
  if (ConsumeIf(TokenKind::kTrigger)) {
    return ParseCreateTrigger(create_keyword, temporary);
  }
  if (temporary) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
  }

  bool unique = false;
  if (ConsumeIf(TokenKind::kUnique)) {
    unique = true;
  }
  if (ConsumeIf(TokenKind::kIndex)) {
    return ParseCreateIndex(create_keyword, unique);
  }
  if (!unique && ConsumeIf(TokenKind::kVirtual)) {
    return ParseCreateVirtualTable(create_keyword);
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
}

StatementResult Parser::ParseAttach() {
  const Token attach_kw = Consume();
  (void)ConsumeIf(TokenKind::kDatabase);
  auto file_expr = ParseGeneralExpression();
  if (!file_expr.has_value()) {
    return std::unexpected(file_expr.error());
  }
  auto as_kw = Expect(TokenKind::kAs, ParseExpectation::kStatement);
  if (!as_kw.has_value()) {
    return std::unexpected(as_kw.error());
  }
  auto schema_name = ParseNameToken(NameClass::kNm);
  if (!schema_name.has_value()) {
    return std::unexpected(schema_name.error());
  }
  return Statement{AttachDatabaseStatement{
      .span = MakeSpan(attach_kw.span.begin(), schema_name->span.end()),
      .file_expression = *file_expr,
      .schema_name = schema_name->span,
  }};
}

StatementResult Parser::ParseDetach() {
  const Token detach_kw = Consume();
  (void)ConsumeIf(TokenKind::kDatabase);
  auto schema_name = ParseNameToken(NameClass::kNm);
  if (!schema_name.has_value()) {
    return std::unexpected(schema_name.error());
  }
  return Statement{DetachDatabaseStatement{
      .span = MakeSpan(detach_kw.span.begin(), schema_name->span.end()),
      .schema_name = schema_name->span,
  }};
}

StatementResult Parser::ParseVacuum() {
  const Token vacuum_kw = Consume();
  ByteOffset end = vacuum_kw.span.end();
  std::optional<SourceSpan> schema_name;
  std::optional<ExpressionId> into_expr;
  if (Peek().kind != TokenKind::kInto && Peek().kind != TokenKind::kSemicolon &&
      Peek().kind != TokenKind::kEndOfInput) {
    auto parsed_schema = ParseNameToken(NameClass::kNm);
    if (!parsed_schema.has_value()) {
      return std::unexpected(parsed_schema.error());
    }
    schema_name = parsed_schema->span;
    end = parsed_schema->span.end();
  }
  if (ConsumeIf(TokenKind::kInto)) {
    auto expr = ParseGeneralExpression();
    if (!expr.has_value()) {
      return std::unexpected(expr.error());
    }
    into_expr = *expr;
    end = expressions_[expr->value].span.end();
  }
  return Statement{VacuumStatement{
      .span = MakeSpan(vacuum_kw.span.begin(), end),
      .schema_name = schema_name,
      .into_expression = into_expr,
  }};
}

StatementResult Parser::ParseCreateVirtualTable(Token create_keyword) {
  auto table_kw = Expect(TokenKind::kTable, ParseExpectation::kStatement);
  if (!table_kw.has_value()) {
    return std::unexpected(table_kw.error());
  }
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  auto table_name = ParseQualifiedName(2U, NameClass::kNm);
  if (!table_name.has_value()) {
    return std::unexpected(table_name.error());
  }
  auto using_kw = Expect(TokenKind::kUsing, ParseExpectation::kStatement);
  if (!using_kw.has_value()) {
    return std::unexpected(using_kw.error());
  }
  auto module_name = ParseNameToken(NameClass::kNm);
  if (!module_name.has_value()) {
    return std::unexpected(module_name.error());
  }

  ByteOffset end = module_name->span.end();
  std::vector<SourceSpan> module_arguments;
  if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    if (Peek().kind == TokenKind::kRightParenthesis) {
      end = Consume().span.end();
    } else {
      int depth = 1;
      std::optional<ByteOffset> arg_begin;
      ByteOffset arg_end{};
      while (true) {
        const Token tok = Peek();
        if (tok.kind == TokenKind::kEndOfInput || tok.kind == TokenKind::kSemicolon) {
          return std::unexpected(Unexpected(tok, ParseExpectation::kRightParenthesis));
        }
        if (tok.kind == TokenKind::kRightParenthesis && depth == 1) {
          if (arg_begin.has_value()) {
            module_arguments.push_back(MakeSpan(*arg_begin, arg_end));
          } else {
            module_arguments.emplace_back();
          }
          end = Consume().span.end();
          break;
        }
        if (tok.kind == TokenKind::kComma && depth == 1) {
          if (module_arguments.size() >= options_.maximum_columns) {
            return std::unexpected(ResourceLimit(tok));
          }
          if (arg_begin.has_value()) {
            module_arguments.push_back(MakeSpan(*arg_begin, arg_end));
          } else {
            module_arguments.emplace_back();
          }
          arg_begin.reset();
          static_cast<void>(Consume());
          continue;
        }
        if (tok.kind == TokenKind::kLeftParenthesis) {
          ++depth;
        } else if (tok.kind == TokenKind::kRightParenthesis) {
          --depth;
        }
        const Token consumed = Consume();
        if (!arg_begin.has_value()) {
          arg_begin = consumed.span.begin();
        }
        arg_end = consumed.span.end();
      }
    }
  }

  return CreateVirtualTableStatement{
      .span = MakeSpan(create_keyword.span.begin(), end),
      .if_not_exists = *if_not_exists,
      .name = std::move(*table_name),
      .module_name = module_name->span,
      .module_arguments = std::move(module_arguments),
  };
}

}  // namespace modern_sqlite::syntax_detail
