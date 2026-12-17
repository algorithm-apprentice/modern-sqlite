#include "parser_internal.hpp"

namespace modern_sqlite::syntax_detail {

StatementResult Parser::ParseCreateView(Token create_keyword, bool temporary) {
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  std::vector<SourceSpan> columns;
  if (ConsumeIf(TokenKind::LeftParenthesis)) {
    while (true) {
      if (columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult column = ParseNameToken(NameClass::Nm);
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      columns.push_back(column->span);
      if (ConsumeIf(TokenKind::Comma)) {
        continue;
      }
      TokenResult right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
      if (!right.has_value()) {
        return std::unexpected(right.error());
      }
      break;
    }
  }
  TokenResult as_keyword = Expect(TokenKind::As, ParseExpectation::SqlStatement);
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
  auto name = ParseQualifiedName(2U, NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  TriggerTiming timing = TriggerTiming::Before;
  if (ConsumeIf(TokenKind::Before)) {
    timing = TriggerTiming::Before;
  } else if (ConsumeIf(TokenKind::After)) {
    timing = TriggerTiming::After;
  } else if (ConsumeIf(TokenKind::Instead)) {
    TokenResult of_keyword = Expect(TokenKind::Of, ParseExpectation::SqlStatement);
    if (!of_keyword.has_value()) {
      return std::unexpected(of_keyword.error());
    }
    timing = TriggerTiming::InsteadOf;
  }
  TriggerEvent event = TriggerEvent::Insert;
  std::vector<SourceSpan> update_columns;
  if (ConsumeIf(TokenKind::Insert)) {
    event = TriggerEvent::Insert;
  } else if (ConsumeIf(TokenKind::Delete)) {
    event = TriggerEvent::Delete;
  } else if (ConsumeIf(TokenKind::Update)) {
    event = TriggerEvent::Update;
    if (ConsumeIf(TokenKind::Of)) {
      while (true) {
        if (update_columns.size() >= options_.maximum_columns) {
          return std::unexpected(ResourceLimit(Peek()));
        }
        TokenResult column = ParseNameToken(NameClass::Nm);
        if (!column.has_value()) {
          return std::unexpected(column.error());
        }
        update_columns.push_back(column->span);
        if (!ConsumeIf(TokenKind::Comma)) {
          break;
        }
      }
    }
  } else {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
  }
  TokenResult on_keyword = Expect(TokenKind::On, ParseExpectation::SqlStatement);
  if (!on_keyword.has_value()) {
    return std::unexpected(on_keyword.error());
  }
  auto target = ParseQualifiedName(2U, NameClass::Nm);
  if (!target.has_value()) {
    return std::unexpected(target.error());
  }
  bool for_each_row = false;
  if (ConsumeIf(TokenKind::For)) {
    TokenResult each_keyword = Expect(TokenKind::Each, ParseExpectation::SqlStatement);
    if (!each_keyword.has_value()) {
      return std::unexpected(each_keyword.error());
    }
    TokenResult row_keyword = Expect(TokenKind::Row, ParseExpectation::SqlStatement);
    if (!row_keyword.has_value()) {
      return std::unexpected(row_keyword.error());
    }
    for_each_row = true;
  }
  std::optional<ExpressionId> when_expr;
  if (ConsumeIf(TokenKind::When)) {
    ExpressionResult parsed_when = ParseGeneralExpression();
    if (!parsed_when.has_value()) {
      return std::unexpected(parsed_when.error());
    }
    when_expr = *parsed_when;
  }
  TokenResult begin_keyword = Expect(TokenKind::Begin, ParseExpectation::SqlStatement);
  if (!begin_keyword.has_value()) {
    return std::unexpected(begin_keyword.error());
  }
  std::vector<TriggerBodyStatement> body;
  while (Peek().kind != TokenKind::End) {
    const Token stmt_token = Peek();
    if (stmt_token.kind == TokenKind::Illegal) {
      return std::unexpected(IllegalToken(stmt_token));
    }
    std::optional<WithClause> with_clause;
    if (stmt_token.kind == TokenKind::With) {
      auto parsed_with = ParseWithClause();
      if (!parsed_with.has_value()) {
        return std::unexpected(parsed_with.error());
      }
      with_clause = std::move(*parsed_with);
    }
    const Token next = Peek();
    if (next.kind == TokenKind::Select || next.kind == TokenKind::Values) {
      SelectQueryResult query = with_clause.has_value()
                                    ? ParseSelectQueryWithClause(std::move(*with_clause))
                                    : ParseSelectQuery(false);
      if (!query.has_value()) {
        return std::unexpected(query.error());
      }
      const SelectQueryId query_id{select_queries_.size()};
      select_queries_.push_back(std::move(*query));
      body.emplace_back(query_id);
    } else if (next.kind == TokenKind::Insert || next.kind == TokenKind::Replace) {
      StatementResult stmt = ParseInsert(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<InsertStatement>(std::move(*stmt)));
    } else if (next.kind == TokenKind::Update) {
      StatementResult stmt = ParseUpdate(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<UpdateStatement>(std::move(*stmt)));
    } else if (next.kind == TokenKind::Delete) {
      StatementResult stmt = ParseDelete(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<DeleteStatement>(std::move(*stmt)));
    } else {
      return std::unexpected(Unexpected(next, ParseExpectation::SqlStatement));
    }
    TokenResult semi = Expect(TokenKind::Semicolon, ParseExpectation::SqlStatement);
    if (!semi.has_value()) {
      return std::unexpected(semi.error());
    }
  }
  if (body.empty()) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
  }
  TokenResult end_keyword = Expect(TokenKind::End, ParseExpectation::SqlStatement);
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

std::expected<bool, ParseFailure> Parser::ParseIfExists() {
  if (!ConsumeIf(TokenKind::If)) {
    return false;
  }
  TokenResult exists = Expect(TokenKind::Exists, ParseExpectation::SqlStatement);
  if (!exists.has_value()) {
    return std::unexpected(exists.error());
  }
  return true;
}

StatementResult Parser::ParseDrop() {
  const Token drop_keyword = Consume();
  const Token kind_token = Peek();
  DropObjectKind kind = DropObjectKind::View;
  if (kind_token.kind == TokenKind::Table) {
    static_cast<void>(Consume());
    kind = DropObjectKind::Table;
  } else if (kind_token.kind == TokenKind::Index) {
    static_cast<void>(Consume());
    kind = DropObjectKind::Index;
  } else if (kind_token.kind == TokenKind::View) {
    static_cast<void>(Consume());
    kind = DropObjectKind::View;
  } else if (kind_token.kind == TokenKind::Trigger) {
    static_cast<void>(Consume());
    kind = DropObjectKind::Trigger;
  } else {
    return std::unexpected(Unexpected(kind_token, ParseExpectation::SqlStatement));
  }
  auto if_exists = ParseIfExists();
  if (!if_exists.has_value()) {
    return std::unexpected(if_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::Nm);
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
  if (Peek().kind != TokenKind::Semicolon && Peek().kind != TokenKind::EndOfInput) {
    auto parsed = ParseQualifiedName(2U, NameClass::Nm);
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
  auto name = ParseQualifiedName(2U, NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  const auto parse_pragma_value = [this]() -> std::expected<SourceSpan, ParseFailure> {
    const Token first = Peek();
    if (first.kind == TokenKind::Plus || first.kind == TokenKind::Minus) {
      static_cast<void>(Consume());
      const Token num = Peek();
      if (num.kind != TokenKind::Integer && num.kind != TokenKind::Float &&
          num.kind != TokenKind::QuotedNumber) {
        return std::unexpected(Unexpected(num, ParseExpectation::Expression));
      }
      static_cast<void>(Consume());
      return MakeSpan(first.span.begin(), num.span.end());
    }
    if (first.kind == TokenKind::Integer || first.kind == TokenKind::Float ||
        first.kind == TokenKind::QuotedNumber || first.kind == TokenKind::String ||
        first.kind == TokenKind::Identifier || IsKeyword(first.kind) ||
        IsNameToken(first.kind, NameClass::Nm)) {
      static_cast<void>(Consume());
      return first.span;
    }
    return std::unexpected(Unexpected(first, ParseExpectation::Expression));
  };
  std::optional<SourceSpan> value;
  bool has_value = false;
  bool is_call_syntax = false;
  ByteOffset end = name->span.end();
  if (ConsumeIf(TokenKind::Equality)) {
    auto parsed = parse_pragma_value();
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    value = *parsed;
    has_value = true;
    end = parsed->end();
  } else if (ConsumeIf(TokenKind::LeftParenthesis)) {
    auto parsed = parse_pragma_value();
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    TokenResult right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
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
  TokenResult table_keyword = Expect(TokenKind::Table, ParseExpectation::SqlStatement);
  if (!table_keyword.has_value()) {
    return std::unexpected(table_keyword.error());
  }
  auto table_name = ParseQualifiedName(2U, NameClass::Nm);
  if (!table_name.has_value()) {
    return std::unexpected(table_name.error());
  }
  if (ConsumeIf(TokenKind::Rename)) {
    if (ConsumeIf(TokenKind::To)) {
      TokenResult new_name = ParseNameToken(NameClass::Nm);
      if (!new_name.has_value()) {
        return std::unexpected(new_name.error());
      }
      return Statement{AlterTableStatement{
          .span = MakeSpan(alter_keyword.span.begin(), new_name->span.end()),
          .table = std::move(*table_name),
          .action = AlterTableRenameTable{.new_name = new_name->span},
      }};
    }
    static_cast<void>(ConsumeIf(TokenKind::ColumnKeyword));
    TokenResult old_name = ParseNameToken(NameClass::Nm);
    if (!old_name.has_value()) {
      return std::unexpected(old_name.error());
    }
    TokenResult to_keyword = Expect(TokenKind::To, ParseExpectation::SqlStatement);
    if (!to_keyword.has_value()) {
      return std::unexpected(to_keyword.error());
    }
    TokenResult new_name = ParseNameToken(NameClass::Nm);
    if (!new_name.has_value()) {
      return std::unexpected(new_name.error());
    }
    return Statement{AlterTableStatement{
        .span = MakeSpan(alter_keyword.span.begin(), new_name->span.end()),
        .table = std::move(*table_name),
        .action = AlterTableRenameColumn{.old_name = old_name->span, .new_name = new_name->span},
    }};
  }
  if (ConsumeIf(TokenKind::Add)) {
    if (Peek().kind == TokenKind::Constraint || Peek().kind == TokenKind::Check) {
      return std::unexpected(Unsupported(Peek()));
    }
    static_cast<void>(ConsumeIf(TokenKind::ColumnKeyword));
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
  if (ConsumeIf(TokenKind::Drop)) {
    if (Peek().kind == TokenKind::Constraint) {
      return std::unexpected(Unsupported(Peek()));
    }
    static_cast<void>(ConsumeIf(TokenKind::ColumnKeyword));
    TokenResult col_name = ParseNameToken(NameClass::Nm);
    if (!col_name.has_value()) {
      return std::unexpected(col_name.error());
    }
    return Statement{AlterTableStatement{
        .span = MakeSpan(alter_keyword.span.begin(), col_name->span.end()),
        .table = std::move(*table_name),
        .action = AlterTableDropColumn{.column_name = col_name->span},
    }};
  }
  if (Peek().kind == TokenKind::Alter) {
    return std::unexpected(Unsupported(Peek()));
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
}

StatementResult Parser::ParseCreate() {
  const Token create_keyword = Consume();
  bool temporary = false;
  if (ConsumeIf(TokenKind::Temp)) {
    temporary = true;
  }
  if (ConsumeIf(TokenKind::Table)) {
    return ParseCreateTable(create_keyword, temporary);
  }
  if (ConsumeIf(TokenKind::View)) {
    return ParseCreateView(create_keyword, temporary);
  }
  if (ConsumeIf(TokenKind::Trigger)) {
    return ParseCreateTrigger(create_keyword, temporary);
  }
  if (temporary) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
  }

  bool unique = false;
  if (ConsumeIf(TokenKind::Unique)) {
    unique = true;
  }
  if (ConsumeIf(TokenKind::Index)) {
    return ParseCreateIndex(create_keyword, unique);
  }
  if (!unique && ConsumeIf(TokenKind::Virtual)) {
    return ParseCreateVirtualTable(create_keyword);
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
}

StatementResult Parser::ParseAttach() {
  const Token attach_kw = Consume();
  (void)ConsumeIf(TokenKind::Database);
  auto file_expr = ParseGeneralExpression();
  if (!file_expr.has_value()) {
    return std::unexpected(file_expr.error());
  }
  auto as_kw = Expect(TokenKind::As, ParseExpectation::SqlStatement);
  if (!as_kw.has_value()) {
    return std::unexpected(as_kw.error());
  }
  auto schema_name = ParseNameToken(NameClass::Nm);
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
  (void)ConsumeIf(TokenKind::Database);
  auto schema_name = ParseNameToken(NameClass::Nm);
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
  if (Peek().kind != TokenKind::Into && Peek().kind != TokenKind::Semicolon &&
      Peek().kind != TokenKind::EndOfInput) {
    auto parsed_schema = ParseNameToken(NameClass::Nm);
    if (!parsed_schema.has_value()) {
      return std::unexpected(parsed_schema.error());
    }
    schema_name = parsed_schema->span;
    end = parsed_schema->span.end();
  }
  if (ConsumeIf(TokenKind::Into)) {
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
  auto table_kw = Expect(TokenKind::Table, ParseExpectation::SqlStatement);
  if (!table_kw.has_value()) {
    return std::unexpected(table_kw.error());
  }
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  auto table_name = ParseQualifiedName(2U, NameClass::Nm);
  if (!table_name.has_value()) {
    return std::unexpected(table_name.error());
  }
  auto using_kw = Expect(TokenKind::Using, ParseExpectation::SqlStatement);
  if (!using_kw.has_value()) {
    return std::unexpected(using_kw.error());
  }
  auto module_name = ParseNameToken(NameClass::Nm);
  if (!module_name.has_value()) {
    return std::unexpected(module_name.error());
  }

  ByteOffset end = module_name->span.end();
  std::vector<SourceSpan> module_arguments;
  if (ConsumeIf(TokenKind::LeftParenthesis)) {
    if (Peek().kind == TokenKind::RightParenthesis) {
      end = Consume().span.end();
    } else {
      int depth = 1;
      std::optional<ByteOffset> arg_begin;
      ByteOffset arg_end{};
      while (true) {
        const Token tok = Peek();
        if (tok.kind == TokenKind::EndOfInput || tok.kind == TokenKind::Semicolon) {
          return std::unexpected(Unexpected(tok, ParseExpectation::RightParenthesis));
        }
        if (tok.kind == TokenKind::RightParenthesis && depth == 1) {
          if (arg_begin.has_value()) {
            module_arguments.push_back(MakeSpan(*arg_begin, arg_end));
          } else {
            module_arguments.emplace_back();
          }
          end = Consume().span.end();
          break;
        }
        if (tok.kind == TokenKind::Comma && depth == 1) {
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
        if (tok.kind == TokenKind::LeftParenthesis) {
          ++depth;
        } else if (tok.kind == TokenKind::RightParenthesis) {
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
