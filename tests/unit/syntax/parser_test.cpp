#include "modern_sqlite/syntax/parser.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {
namespace {

static_assert(!std::is_copy_constructible_v<ParseOutput>);
static_assert(!std::is_copy_assignable_v<ParseOutput>);
static_assert(std::is_nothrow_move_constructible_v<ParseOutput>);
static_assert(std::is_nothrow_move_assignable_v<ParseOutput>);
static_assert(kMaximumExpressionConstructionDepth == 1000U);
static_assert(kMaximumParserRecursionDepth == 512U);
static_assert(ParseOptions{}.maximum_compound_terms == 500U);

[[nodiscard]] ParseOutput ParseOrThrow(std::string_view sql) {
  ParseResult result = ParseOne(Utf8View{sql});
  if (!result.has_value()) {
    throw std::runtime_error{std::string{ParseErrorMessage(result.error())}};
  }
  return std::move(*result);
}

[[nodiscard]] const SyntaxTree& RequiredTree(const ParseOutput& output) {
  if (!output.tree.has_value()) {
    throw std::runtime_error{"parser returned no syntax tree"};
  }
  return *output.tree;
}

[[nodiscard]] std::string_view SpanText(Utf8View source, SourceSpan span) {
  const auto text = Slice(source, span);
  if (!text.has_value()) {
    throw std::runtime_error{"invalid test span"};
  }
  return text->bytes();
}

[[nodiscard]] std::string_view SpanText(const SyntaxTree& tree, SourceSpan span) {
  return SpanText(tree.source(), span);
}

[[nodiscard]] ExpressionId FindExpression(const SyntaxTree& tree, std::string_view text) {
  for (std::size_t index = 0; index < tree.expressions().size(); ++index) {
    if (SpanText(tree, tree.expressions()[index].span) == text) {
      return ExpressionId{index};
    }
  }
  throw std::runtime_error{"expression text not found"};
}

[[nodiscard]] const SelectStatement& Select(const SyntaxTree& tree) {
  return std::get<SelectStatement>(tree.statement());
}

[[nodiscard]] const SelectCore& FirstSelectCore(const SyntaxTree& tree) {
  return std::get<SelectCore>(Select(tree).first);
}

[[nodiscard]] const CreateTableStatement& CreateTable(const SyntaxTree& tree) {
  return std::get<CreateTableStatement>(tree.statement());
}

[[nodiscard]] const CreateIndexStatement& CreateIndex(const SyntaxTree& tree) {
  return std::get<CreateIndexStatement>(tree.statement());
}

[[nodiscard]] const AnalyzeStatement& Analyze(const SyntaxTree& tree) {
  return std::get<AnalyzeStatement>(tree.statement());
}

[[nodiscard]] const InsertStatement& Insert(const SyntaxTree& tree) {
  return std::get<InsertStatement>(tree.statement());
}

TEST(Parser, PreservesNativeScalarInListsSpansFlagsAndNestedValueOwners) {
  const std::string sql =
      "SELECT a NOT IN (?1,lower('A'),(SELECT 2)+0),"
      "missing IN (),(SELECT missing()) IN (); SELECT 99";
  const auto output = ParseOrThrow(sql);
  const auto& tree = RequiredTree(output);
  const auto& core = FirstSelectCore(tree);
  ASSERT_EQ(3U, core.result_columns.size());
  const auto& first =
      std::get<InExpression>(tree.expression(core.result_columns[0].expression).payload);
  EXPECT_TRUE(first.negated);
  EXPECT_TRUE(first.has_local_function);
  EXPECT_EQ("NOT IN", SpanText(tree, first.operator_span));
  EXPECT_EQ("(?1,lower('A'),(SELECT 2)+0)", SpanText(tree, first.list_span));
  ASSERT_EQ(3U, first.values.size());
  EXPECT_TRUE(std::holds_alternative<VariableExpression>(tree.expression(first.values[0]).payload));
  const auto& empty =
      std::get<InExpression>(tree.expression(core.result_columns[1].expression).payload);
  EXPECT_TRUE(empty.values.empty());
  EXPECT_FALSE(empty.has_local_function);
  const auto& discarded =
      std::get<InExpression>(tree.expression(core.result_columns[2].expression).payload);
  EXPECT_FALSE(discarded.has_local_function);
  EXPECT_EQ(2U, tree.select_queries().size());
  EXPECT_EQ(sql.find(';') + 1U, output.next_offset.value());
}

TEST(Parser, RejectsMalformedAndExplicitlyDeferredInProductionsWithoutAcceptingAPrefix) {
  for (const std::string_view sql : {
           "SELECT 1 IN (,1)",
           "SELECT 1 IN (1,)",
           "SELECT 1 IN (1,,2)",
           "SELECT 1 IN (1",
           "SELECT * IN ()",
           "SELECT 1 NOT IN () 2",
           "SELECT (1,2) IN ((1,2),(3,4))",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_FALSE(ParseOne(Utf8View{sql}).has_value());
  }
  for (const std::string_view sql : {
           "SELECT 1 IN t",
           "SELECT 1 NOT IN main.t",
           "SELECT 1 IN f(1)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(ParseOne(Utf8View{sql}).has_value());
  }
}

TEST(Parser, RetainsNativeEmptyListDepthDeletionAndCachedFunctionProvenance) {
  std::string deep = "SELECT 1";
  for (std::size_t index = 1; index < kMaximumExpressionConstructionDepth; ++index) {
    deep += "+1";
  }
  deep += " IN ()";
  EXPECT_TRUE(ParseOne(Utf8View{deep}).has_value());
  std::string repeated = "SELECT 1";
  constexpr std::size_t kEmptyLists = 4096;
  for (std::size_t index = 0; index < kEmptyLists; ++index) {
    repeated += " IN ()";
  }
  const auto parsed = ParseOrThrow(repeated);
  const auto& tree = RequiredTree(parsed);
  const auto root = FirstSelectCore(tree).result_columns.front().expression;
  EXPECT_FALSE(ExpressionHasLocalFunction(tree.expressions(), root));
}

TEST(Parser, ParsesFlatScalarExistsAndValuesQueryOwners) {
  const ParseOutput output = ParseOrThrow(
      "SELECT (SELECT EXISTS(VALUES(?1),(2))) AS x,"
      "EXISTS(SELECT name FROM items ORDER BY id DESC LIMIT 2 OFFSET ?2)");
  const SyntaxTree& tree = RequiredTree(output);
  ASSERT_EQ(3U, tree.select_queries().size());
  const auto& root = FirstSelectCore(tree);
  ASSERT_EQ(2U, root.result_columns.size());
  const auto& scalar =
      std::get<SubqueryExpression>(tree.expression(root.result_columns[0].expression).payload);
  EXPECT_EQ(SubqueryKind::Scalar, scalar.kind);
  const auto& scalar_core = std::get<SelectCore>(tree.select_query(scalar.query).first);
  const auto& inner_exists = std::get<SubqueryExpression>(
      tree.expression(scalar_core.result_columns[0].expression).payload);
  EXPECT_EQ(SubqueryKind::Exists, inner_exists.kind);
  EXPECT_EQ(2U, std::get<ValuesCore>(tree.select_query(inner_exists.query).first).rows.size());
  const auto& exists =
      std::get<SubqueryExpression>(tree.expression(root.result_columns[1].expression).payload);
  const auto& child = tree.select_query(exists.query);
  EXPECT_EQ(SubqueryKind::Exists, exists.kind);
  ASSERT_TRUE(child.limit.has_value());
  EXPECT_TRUE(child.limit->offset.has_value());
  ASSERT_EQ(1U, child.order_by.size());
  EXPECT_EQ(SortOrder::Descending, child.order_by[0].order);
}

TEST(Parser, SharesRecursionBudgetAcrossNestedQueryAndExpressionScopes) {
  const auto nested = [](std::size_t levels) {
    std::string sql = "1";
    for (std::size_t level = 0; level < levels; ++level) {
      sql = std::string(16, '(') + "(SELECT " + sql + ")" + std::string(16, ')');
    }
    return "SELECT " + sql;
  };
  EXPECT_TRUE(ParseOne(Utf8View{nested(8)}).has_value());
  const auto rejected = ParseOne(Utf8View{nested(32)});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ParseErrorCode::ParserDepthExceeded, rejected.error().code);
}

[[nodiscard]] const UpdateStatement& Update(const SyntaxTree& tree) {
  return std::get<UpdateStatement>(tree.statement());
}

[[nodiscard]] const DeleteStatement& Delete(const SyntaxTree& tree) {
  return std::get<DeleteStatement>(tree.statement());
}

[[nodiscard]] const Expression& ResultExpression(const SyntaxTree& tree,
                                                 std::size_t result_index = 0) {
  return tree.expression(FirstSelectCore(tree).result_columns.at(result_index).expression);
}

template <typename T>
[[nodiscard]] const T& RequiredOptional(const std::optional<T>& value) {
  if (!value.has_value()) {
    throw std::runtime_error{"required optional test value is absent"};
  }
  return value.value();
}

struct ParserCorpusCase {
  std::string name;
  std::string sqlite_outcome;
  std::string modern_outcome;
  std::string sql;
};

[[nodiscard]] std::filesystem::path ParserFixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "parser" / "sqlite-3.54.0-parser.tsv";
}

[[nodiscard]] std::vector<ParserCorpusCase> ReadParserCorpus() {
  std::ifstream input{ParserFixturePath()};
  if (!input) {
    throw std::runtime_error{"unable to open parser fixture"};
  }
  std::vector<ParserCorpusCase> cases;
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty() || line.front() == '#') {
      continue;
    }
    const std::size_t first_tab = line.find('\t');
    const std::size_t second_tab = line.find('\t', first_tab + 1U);
    const std::size_t third_tab = line.find('\t', second_tab + 1U);
    if (first_tab == std::string::npos || second_tab == std::string::npos ||
        third_tab == std::string::npos) {
      throw std::runtime_error{"invalid parser fixture row"};
    }
    cases.push_back(ParserCorpusCase{
        .name = line.substr(0, first_tab),
        .sqlite_outcome = line.substr(first_tab + 1U, second_tab - first_tab - 1U),
        .modern_outcome = line.substr(second_tab + 1U, third_tab - second_tab - 1U),
        .sql = line.substr(third_tab + 1U),
    });
  }
  return cases;
}

TEST(ParserApi, ProvidesStableNamesAndMessages) {
  EXPECT_EQ("illegal_token", ParseErrorCodeName(ParseErrorCode::IllegalToken));
  EXPECT_EQ("unexpected_token", ParseErrorCodeName(ParseErrorCode::UnexpectedToken));
  EXPECT_EQ("unsupported_syntax", ParseErrorCodeName(ParseErrorCode::UnsupportedSyntax));
  EXPECT_EQ("resource_limit_exceeded", ParseErrorCodeName(ParseErrorCode::ResourceLimitExceeded));
  EXPECT_EQ("expression_depth_exceeded",
            ParseErrorCodeName(ParseErrorCode::ExpressionDepthExceeded));
  EXPECT_EQ("parser_depth_exceeded", ParseErrorCodeName(ParseErrorCode::ParserDepthExceeded));
  EXPECT_EQ("internal_invariant", ParseErrorCodeName(ParseErrorCode::InternalInvariant));
  EXPECT_EQ("unknown",
            ParseErrorCodeName(static_cast<ParseErrorCode>(255)));  // NOLINT

  EXPECT_EQ("statement", ParseExpectationName(ParseExpectation::SqlStatement));
  EXPECT_EQ("expression", ParseExpectationName(ParseExpectation::Expression));
  EXPECT_EQ("comma_or_right_parenthesis",
            ParseExpectationName(ParseExpectation::CommaOrRightParenthesis));
  EXPECT_EQ("unknown",
            ParseExpectationName(static_cast<ParseExpectation>(255)));  // NOLINT

  EXPECT_EQ("unrecognized token",
            ParseErrorMessage(ParseError{.code = ParseErrorCode::IllegalToken}));
  EXPECT_EQ("incomplete input", ParseErrorMessage(ParseError{
                                    .code = ParseErrorCode::UnexpectedToken,
                                    .actual = TokenKind::EndOfInput,
                                }));
  EXPECT_EQ("syntax error", ParseErrorMessage(ParseError{
                                .code = ParseErrorCode::UnexpectedToken,
                                .actual = TokenKind::Select,
                            }));
  EXPECT_EQ("unsupported syntax",
            ParseErrorMessage(ParseError{.code = ParseErrorCode::UnsupportedSyntax}));
  EXPECT_EQ("resource limit exceeded",
            ParseErrorMessage(ParseError{.code = ParseErrorCode::ResourceLimitExceeded}));
  EXPECT_EQ("expression depth exceeded",
            ParseErrorMessage(ParseError{.code = ParseErrorCode::ExpressionDepthExceeded}));
  EXPECT_EQ("parser depth exceeded",
            ParseErrorMessage(ParseError{.code = ParseErrorCode::ParserDepthExceeded}));
  EXPECT_EQ("internal parser invariant failed",
            ParseErrorMessage(ParseError{.code = ParseErrorCode::InternalInvariant}));
}

TEST(ParserDml, ParsesSingleRowInsertAndDefaultValues) {
  const ParseOutput values_output =
      ParseOrThrow("INSERT INTO main.items(id, name) VALUES(?1, 'alpha')");
  const SyntaxTree& values_tree = RequiredTree(values_output);
  const InsertStatement& insert = Insert(values_tree);
  ASSERT_EQ(2U, insert.table.parts.size());
  EXPECT_EQ("main", SpanText(values_tree, insert.table.parts[0]));
  EXPECT_EQ("items", SpanText(values_tree, insert.table.parts[1]));
  ASSERT_EQ(2U, insert.columns.size());
  EXPECT_EQ("id", SpanText(values_tree, insert.columns[0]));
  EXPECT_EQ("name", SpanText(values_tree, insert.columns[1]));
  const auto& values = std::get<InsertValuesSource>(insert.source);
  ASSERT_EQ(2U, values.values.size());
  EXPECT_EQ("?1", SpanText(values_tree, values_tree.expression(values.values[0]).span));
  EXPECT_EQ("'alpha'", SpanText(values_tree, values_tree.expression(values.values[1]).span));

  const ParseOutput default_output = ParseOrThrow("INSERT INTO items DEFAULT VALUES");
  const InsertStatement& defaults = Insert(RequiredTree(default_output));
  EXPECT_TRUE(defaults.columns.empty());
  EXPECT_TRUE(std::holds_alternative<InsertDefaultValuesSource>(defaults.source));
}

TEST(ParserDml, ParsesUpdateAssignmentsAndDeletePredicate) {
  const ParseOutput update_output = ParseOrThrow("UPDATE items SET name=?1, id=id+1 WHERE id=2");
  const SyntaxTree& update_tree = RequiredTree(update_output);
  const UpdateStatement& update = Update(update_tree);
  EXPECT_EQ("items", SpanText(update_tree, update.table.parts.front()));
  ASSERT_EQ(2U, update.assignments.size());
  EXPECT_EQ("name", SpanText(update_tree, update.assignments[0].column));
  EXPECT_EQ("?1",
            SpanText(update_tree, update_tree.expression(update.assignments[0].expression).span));
  EXPECT_EQ("id", SpanText(update_tree, update.assignments[1].column));
  EXPECT_EQ("id+1",
            SpanText(update_tree, update_tree.expression(update.assignments[1].expression).span));
  ASSERT_TRUE(update.where.has_value());
  EXPECT_EQ("id=2", SpanText(update_tree, update_tree.expression(*update.where).span));

  const ParseOutput delete_output = ParseOrThrow("DELETE FROM main.items WHERE id<10");
  const SyntaxTree& delete_tree = RequiredTree(delete_output);
  const DeleteStatement& delete_statement = Delete(delete_tree);
  ASSERT_EQ(2U, delete_statement.table.parts.size());
  ASSERT_TRUE(delete_statement.where.has_value());
  EXPECT_EQ("id<10", SpanText(delete_tree, delete_tree.expression(*delete_statement.where).span));
}

TEST(ParserTransactions, ParsesTransactionAndSavepointStatements) {
  {
    SCOPED_TRACE("begin");
    const ParseOutput output = ParseOrThrow("BEGIN");
    const Statement& statement = RequiredTree(output).statement();
    const auto* begin = std::get_if<BeginTransactionStatement>(&statement);
    ASSERT_NE(nullptr, begin);
    EXPECT_EQ(BeginTransactionMode::Deferred, begin->mode);
    EXPECT_FALSE(begin->transaction_keyword);
  }
  {
    SCOPED_TRACE("begin immediate");
    const ParseOutput output = ParseOrThrow("BEGIN IMMEDIATE TRANSACTION");
    const Statement& statement = RequiredTree(output).statement();
    const auto* begin = std::get_if<BeginTransactionStatement>(&statement);
    ASSERT_NE(nullptr, begin);
    EXPECT_EQ(BeginTransactionMode::Immediate, begin->mode);
    EXPECT_TRUE(begin->transaction_keyword);
  }
  {
    SCOPED_TRACE("begin deferred");
    const ParseOutput output = ParseOrThrow("BEGIN DEFERRED TRANSACTION");
    const Statement& statement = RequiredTree(output).statement();
    const auto* begin = std::get_if<BeginTransactionStatement>(&statement);
    ASSERT_NE(nullptr, begin);
    EXPECT_EQ(BeginTransactionMode::Deferred, begin->mode);
    EXPECT_TRUE(begin->transaction_keyword);
  }
  {
    SCOPED_TRACE("begin exclusive");
    const ParseOutput output = ParseOrThrow("BEGIN EXCLUSIVE TRANSACTION");
    const Statement& statement = RequiredTree(output).statement();
    const auto* begin = std::get_if<BeginTransactionStatement>(&statement);
    ASSERT_NE(nullptr, begin);
    EXPECT_EQ(BeginTransactionMode::Exclusive, begin->mode);
    EXPECT_TRUE(begin->transaction_keyword);
  }
  {
    SCOPED_TRACE("begin exclusive without transaction keyword");
    const ParseOutput output = ParseOrThrow("BEGIN EXCLUSIVE");
    const Statement& statement = RequiredTree(output).statement();
    const auto* begin = std::get_if<BeginTransactionStatement>(&statement);
    ASSERT_NE(nullptr, begin);
    EXPECT_EQ(BeginTransactionMode::Exclusive, begin->mode);
    EXPECT_FALSE(begin->transaction_keyword);
  }
  {
    SCOPED_TRACE("commit");
    const ParseOutput output = ParseOrThrow("COMMIT");
    const Statement& statement = RequiredTree(output).statement();
    const auto* commit = std::get_if<CommitTransactionStatement>(&statement);
    ASSERT_NE(nullptr, commit);
    EXPECT_EQ(CommitTransactionSyntax::Commit, commit->syntax);
    EXPECT_FALSE(commit->transaction_keyword);
  }
  {
    SCOPED_TRACE("end");
    const ParseOutput output = ParseOrThrow("END TRANSACTION");
    const Statement& statement = RequiredTree(output).statement();
    const auto* commit = std::get_if<CommitTransactionStatement>(&statement);
    ASSERT_NE(nullptr, commit);
    EXPECT_EQ(CommitTransactionSyntax::End, commit->syntax);
    EXPECT_TRUE(commit->transaction_keyword);
  }
  {
    SCOPED_TRACE("rollback");
    const ParseOutput output = ParseOrThrow("ROLLBACK TRANSACTION");
    const Statement& statement = RequiredTree(output).statement();
    const auto* rollback = std::get_if<RollbackTransactionStatement>(&statement);
    ASSERT_NE(nullptr, rollback);
    EXPECT_TRUE(rollback->transaction_keyword);
  }
  {
    SCOPED_TRACE("savepoint");
    const ParseOutput output = ParseOrThrow("SAVEPOINT \"CaseName\"");
    const SyntaxTree& tree = RequiredTree(output);
    const auto* savepoint = std::get_if<SavepointStatement>(&tree.statement());
    ASSERT_NE(nullptr, savepoint);
    EXPECT_EQ("\"CaseName\"", SpanText(tree, savepoint->name));
  }
  {
    SCOPED_TRACE("release");
    const ParseOutput output = ParseOrThrow("RELEASE SAVEPOINT s");
    const SyntaxTree& tree = RequiredTree(output);
    const auto* release = std::get_if<ReleaseSavepointStatement>(&tree.statement());
    ASSERT_NE(nullptr, release);
    EXPECT_TRUE(release->savepoint_keyword);
    EXPECT_EQ("s", SpanText(tree, release->name));
  }
  {
    SCOPED_TRACE("release without keyword");
    const ParseOutput output = ParseOrThrow("RELEASE s");
    const SyntaxTree& tree = RequiredTree(output);
    const auto* release = std::get_if<ReleaseSavepointStatement>(&tree.statement());
    ASSERT_NE(nullptr, release);
    EXPECT_FALSE(release->savepoint_keyword);
    EXPECT_EQ("s", SpanText(tree, release->name));
  }
  {
    SCOPED_TRACE("rollback to");
    const ParseOutput output = ParseOrThrow("ROLLBACK TRANSACTION TO SAVEPOINT s");
    const SyntaxTree& tree = RequiredTree(output);
    const auto* rollback_to = std::get_if<RollbackToSavepointStatement>(&tree.statement());
    ASSERT_NE(nullptr, rollback_to);
    EXPECT_TRUE(rollback_to->transaction_keyword);
    EXPECT_TRUE(rollback_to->savepoint_keyword);
    EXPECT_EQ("s", SpanText(tree, rollback_to->name));
  }
  {
    SCOPED_TRACE("rollback to without optional keywords");
    const ParseOutput output = ParseOrThrow("ROLLBACK TO s");
    const SyntaxTree& tree = RequiredTree(output);
    const auto* rollback_to = std::get_if<RollbackToSavepointStatement>(&tree.statement());
    ASSERT_NE(nullptr, rollback_to);
    EXPECT_FALSE(rollback_to->transaction_keyword);
    EXPECT_FALSE(rollback_to->savepoint_keyword);
    EXPECT_EQ("s", SpanText(tree, rollback_to->name));
  }
}

TEST(ParserDml, RejectsDeferredWritableSqlExtensions) {
  for (const std::string_view sql : {
           "DELETE FROM t LIMIT 1",
           "UPDATE t SET a=1 ORDER BY a",
           "UPDATE t SET a=1 LIMIT 1",
           "BEGIN TRANSACTION tx",
           "BEGIN IMMEDIATE TRANSACTION tx",
           "COMMIT TRANSACTION tx",
           "END TRANSACTION tx",
           "ROLLBACK TRANSACTION tx",
           "ROLLBACK TRANSACTION tx TO SAVEPOINT s",
           "SAVEPOINT parent.child",
           "RELEASE parent.child",
           "ROLLBACK TO parent.child",
       }) {
    const ParseResult parsed = ParseOne(Utf8View{sql});
    ASSERT_FALSE(parsed.has_value()) << sql;
    EXPECT_EQ(ParseErrorCode::UnsupportedSyntax, parsed.error().code) << sql;
  }
  for (const std::string_view sql : {
           "UPDATE t AS target SET a=1",
           "UPDATE t SET a=1 FROM other",
           "UPDATE t AS dst SET (a, b)=(1, 2) FROM other WHERE dst.id=other.id",
           "UPDATE t SET (a, b)=(SELECT 1, 2)",
           "DELETE FROM t AS target WHERE target.a=1",
           "UPDATE t INDEXED BY i SET a=1",
           "UPDATE t NOT INDEXED SET a=1",
           "DELETE FROM t INDEXED BY i",
           "DELETE FROM t NOT INDEXED",
       }) {
    EXPECT_TRUE(ParseOne(Utf8View{sql}).has_value()) << sql;
  }
}

TEST(ParserDml, RejectsMalformedWritableStatementsAsSyntaxErrors) {
  for (const std::string_view sql : {
           "INSERT INTO t() VALUES(1)",
           "INSERT INTO t VALUES()",
           "UPDATE t SET",
           "UPDATE t SET a=",
           "DELETE t",
           "BEGIN IMMEDIATE DEFERRED",
           "ROLLBACK TO",
           "SAVEPOINT",
           "RELEASE SAVEPOINT",
       }) {
    const ParseResult parsed = ParseOne(Utf8View{sql});
    ASSERT_FALSE(parsed.has_value()) << sql;
    EXPECT_EQ(ParseErrorCode::UnexpectedToken, parsed.error().code) << sql;
  }
}

TEST(ParserApi, EnforcesConfigurableSourceAndListLimits) {
  ParseResult oversized_source =
      ParseOne(Utf8View{"SELECT 1"}, ParseOptions{.maximum_source_bytes = 7});
  ASSERT_FALSE(oversized_source.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, oversized_source.error().code);

  for (const std::string_view sql : {
           "SELECT 1, 2",
           "CREATE TABLE t(a, b)",
           "CREATE TABLE t(a, UNIQUE(a, a))",
           "CREATE INDEX i ON t(a, b)",
           "INSERT INTO t(a, b) VALUES(1, 2)",
           "INSERT INTO t VALUES(1, 2)",
           "UPDATE t SET a=1, b=2",
       }) {
    const ParseResult oversized_list = ParseOne(Utf8View{sql}, ParseOptions{.maximum_columns = 1});
    ASSERT_FALSE(oversized_list.has_value()) << sql;
    EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, oversized_list.error().code) << sql;
  }
}

TEST(Parser, PreservesGeneratedAlwaysFallbackWordsInDeclaredTypes) {
  const ParseOutput output =
      ParseOrThrow("CREATE TABLE legacy_type(id INTEGER GENERATED ALWAYS PRIMARY KEY)");
  const SyntaxTree& tree = RequiredTree(output);
  const CreateTableStatement& table = CreateTable(tree);
  ASSERT_EQ(1U, table.columns.size());
  ASSERT_TRUE(table.columns.front().type_name.has_value());
  EXPECT_EQ("INTEGER GENERATED ALWAYS", SpanText(tree, *table.columns.front().type_name));
}

TEST(Parser, MatchesPinnedSqliteDifferentialCorpusPolicy) {
  const std::vector<ParserCorpusCase> cases = ReadParserCorpus();
  ASSERT_EQ(86U, cases.size());

  for (const ParserCorpusCase& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    EXPECT_TRUE(test_case.sqlite_outcome == "ok" || test_case.sqlite_outcome == "semantic_error" ||
                test_case.sqlite_outcome == "syntax_error");
    ParseResult result = ParseOne(Utf8View{test_case.sql});
    if (test_case.modern_outcome == "ok") {
      ASSERT_TRUE(result.has_value()) << ParseErrorMessage(result.error());
      EXPECT_TRUE(result->tree.has_value());
    } else {
      ASSERT_FALSE(result.has_value());
      ParseErrorCode expected = ParseErrorCode::UnexpectedToken;
      if (test_case.modern_outcome == "unsupported") {
        expected = ParseErrorCode::UnsupportedSyntax;
      } else if (test_case.modern_outcome == "illegal") {
        expected = ParseErrorCode::IllegalToken;
      } else {
        ASSERT_EQ("unexpected", test_case.modern_outcome);
      }
      EXPECT_EQ(expected, result.error().code);
    }
  }
}

TEST(Parser, UsesPrepareStyleStatementSlicesAndTailOffsets) {
  const std::string input = " \n;/* empty */; SELECT 1 ; -- gap\n SELECT 2";
  const std::size_t statement_begin = input.find("SELECT 1");
  const std::size_t semicolon = input.find(';', statement_begin);

  const ParseOutput output = ParseOrThrow(input);
  ASSERT_TRUE(output.tree.has_value());
  const SyntaxTree& first_tree = RequiredTree(output);
  EXPECT_EQ(semicolon + 1U, output.next_offset.value());
  EXPECT_EQ(input.substr(statement_begin, semicolon + 1U - statement_begin),
            first_tree.source().bytes());

  const SelectStatement& select = Select(first_tree);
  const SelectCore& core = FirstSelectCore(first_tree);
  EXPECT_EQ("SELECT 1", SpanText(first_tree, select.span));
  ASSERT_EQ(1U, core.result_columns.size());
  EXPECT_EQ("1", SpanText(first_tree, core.result_columns.front().span));

  const ParseOutput second =
      ParseOrThrow(std::string_view{input}.substr(output.next_offset.value()));
  ASSERT_TRUE(second.tree.has_value());
  EXPECT_EQ("SELECT 2", RequiredTree(second).source().bytes());
  EXPECT_EQ(input.size() - output.next_offset.value(), second.next_offset.value());
}

TEST(Parser, ReturnsNoTreeForTriviaAndEmptyStatements) {
  const std::string input = " \n; /* one */ ; -- two\n ";
  const ParseOutput output = ParseOrThrow(input);
  EXPECT_FALSE(output.tree.has_value());
  EXPECT_EQ(input.size(), output.next_offset.value());

  const ParseOutput empty = ParseOrThrow({});
  EXPECT_FALSE(empty.tree.has_value());
  EXPECT_EQ(0U, empty.next_offset.value());
}

TEST(Parser, StopsAtEmbeddedNullAndExcludesTrailingTriviaWithoutSemicolon) {
  std::string input{"  SELECT 1  /* trailing */"};
  input.push_back('\0');
  input.append("SELECT 2");
  const std::size_t logical_end = input.find('\0');

  const ParseOutput output = ParseOrThrow(std::string_view{input.data(), input.size()});
  ASSERT_TRUE(output.tree.has_value());
  const SyntaxTree& tree = RequiredTree(output);
  EXPECT_EQ("SELECT 1", tree.source().bytes());
  EXPECT_EQ(logical_end, output.next_offset.value());
  EXPECT_EQ("SELECT 1", SpanText(tree, Select(tree).span));
}

TEST(Parser, DoesNotTokenizePastATerminatingSemicolon) {
  const std::string input = "SELECT 1; SELECT @";
  const ParseOutput output = ParseOrThrow(input);
  ASSERT_TRUE(output.tree.has_value());
  EXPECT_EQ("SELECT 1;", RequiredTree(output).source().bytes());
  EXPECT_EQ(input.find(';') + 1U, output.next_offset.value());
}

TEST(Parser, BuildsAllInitialPrimaryExpressionKindsWithoutDecoding) {
  const std::string sql =
      "SELECT NULL, 1, 1_2.5, 'x', x'CAFE', CURRENT_DATE, ?1, true, "
      "main.t.c, fn(DISTINCT a), tab.*;";
  const ParseOutput output = ParseOrThrow(sql);
  const SyntaxTree& tree = RequiredTree(output);
  ASSERT_EQ(11U, FirstSelectCore(tree).result_columns.size());

  const auto& null_literal =
      std::get<LiteralExpression>(tree.expression(FindExpression(tree, "NULL")).payload);
  const auto& integer =
      std::get<LiteralExpression>(tree.expression(FindExpression(tree, "1")).payload);
  const auto& real =
      std::get<LiteralExpression>(tree.expression(FindExpression(tree, "1_2.5")).payload);
  const auto& string =
      std::get<LiteralExpression>(tree.expression(FindExpression(tree, "'x'")).payload);
  const auto& blob =
      std::get<LiteralExpression>(tree.expression(FindExpression(tree, "x'CAFE'")).payload);
  const auto& current =
      std::get<LiteralExpression>(tree.expression(FindExpression(tree, "CURRENT_DATE")).payload);
  EXPECT_EQ(LiteralKind::Null, null_literal.kind);
  EXPECT_EQ(LiteralKind::Integer, integer.kind);
  EXPECT_EQ(LiteralKind::Real, real.kind);
  EXPECT_EQ(LiteralKind::String, string.kind);
  EXPECT_EQ(LiteralKind::Blob, blob.kind);
  EXPECT_EQ(LiteralKind::CurrentDate, current.kind);

  EXPECT_TRUE(std::holds_alternative<VariableExpression>(
      tree.expression(FindExpression(tree, "?1")).payload));
  EXPECT_TRUE(std::holds_alternative<IdentifierExpression>(
      tree.expression(FindExpression(tree, "true")).payload));

  const auto& qualified =
      std::get<IdentifierExpression>(tree.expression(FindExpression(tree, "main.t.c")).payload);
  ASSERT_EQ(3U, qualified.name.parts.size());
  EXPECT_EQ("main", SpanText(tree, qualified.name.parts[0]));
  EXPECT_EQ("t", SpanText(tree, qualified.name.parts[1]));
  EXPECT_EQ("c", SpanText(tree, qualified.name.parts[2]));

  const ExpressionId call_id = FindExpression(tree, "fn(DISTINCT a)");
  const auto& call = std::get<FunctionCallExpression>(tree.expression(call_id).payload);
  EXPECT_TRUE(call.distinct);
  ASSERT_EQ(1U, call.arguments.size());
  EXPECT_LT(call.arguments.front().value, call_id.value);

  const auto& wildcard =
      std::get<WildcardExpression>(tree.expression(FindExpression(tree, "tab.*")).payload);
  ASSERT_TRUE(wildcard.qualifier.has_value());
  const QualifiedName& qualifier = RequiredOptional(wildcard.qualifier);
  ASSERT_EQ(1U, qualifier.parts.size());
  EXPECT_EQ("tab", SpanText(tree, qualifier.parts.front()));
}

TEST(Parser, ClassifiesHexadecimalQuotedNumbersAsIntegers) {
  const ParseOutput output = ParseOrThrow("SELECT 0xDE_AD, 1_2.5E+1");
  const SyntaxTree& tree = RequiredTree(output);
  const auto& hexadecimal = std::get<LiteralExpression>(ResultExpression(tree, 0).payload);
  const auto& decimal = std::get<LiteralExpression>(ResultExpression(tree, 1).payload);
  EXPECT_EQ(LiteralKind::Integer, hexadecimal.kind);
  EXPECT_EQ(LiteralKind::Real, decimal.kind);
}

TEST(Parser, AppliesPinnedPrecedenceAndAssociativity) {
  const ParseOutput output = ParseOrThrow("SELECT NOT a = b OR c AND d + e * f");
  const SyntaxTree& tree = RequiredTree(output);
  const auto& root = std::get<BinaryExpression>(ResultExpression(tree).payload);
  EXPECT_EQ(BinaryOperator::Or, root.op);

  const auto& logical_not = std::get<UnaryExpression>(tree.expression(root.left).payload);
  EXPECT_EQ(UnaryOperator::Not, logical_not.op);
  const auto& equality = std::get<BinaryExpression>(tree.expression(logical_not.operand).payload);
  EXPECT_EQ(BinaryOperator::Equal, equality.op);

  const auto& logical_and = std::get<BinaryExpression>(tree.expression(root.right).payload);
  EXPECT_EQ(BinaryOperator::And, logical_and.op);
  const auto& addition = std::get<BinaryExpression>(tree.expression(logical_and.right).payload);
  EXPECT_EQ(BinaryOperator::Add, addition.op);
  const auto& multiplication = std::get<BinaryExpression>(tree.expression(addition.right).payload);
  EXPECT_EQ(BinaryOperator::Multiply, multiplication.op);

  const ParseOutput left_associative = ParseOrThrow("SELECT 10 - 3 - 2");
  const SyntaxTree& left_tree = RequiredTree(left_associative);
  const auto& outer = std::get<BinaryExpression>(ResultExpression(left_tree).payload);
  EXPECT_EQ(BinaryOperator::Subtract, outer.op);
  EXPECT_TRUE(std::holds_alternative<BinaryExpression>(left_tree.expression(outer.left).payload));
  EXPECT_TRUE(std::holds_alternative<LiteralExpression>(left_tree.expression(outer.right).payload));
}

TEST(Parser, MapsEverySupportedOperator) {
  struct BinaryCase {
    std::string_view spelling;
    BinaryOperator expected;
  };
  constexpr std::array binary_cases{
      BinaryCase{.spelling = "OR", .expected = BinaryOperator::Or},
      BinaryCase{.spelling = "AND", .expected = BinaryOperator::And},
      BinaryCase{.spelling = "<", .expected = BinaryOperator::Less},
      BinaryCase{.spelling = "<=", .expected = BinaryOperator::LessOrEqual},
      BinaryCase{.spelling = ">", .expected = BinaryOperator::Greater},
      BinaryCase{.spelling = ">=", .expected = BinaryOperator::GreaterOrEqual},
      BinaryCase{.spelling = "=", .expected = BinaryOperator::Equal},
      BinaryCase{.spelling = "!=", .expected = BinaryOperator::NotEqual},
      BinaryCase{.spelling = "IS", .expected = BinaryOperator::Is},
      BinaryCase{.spelling = "IS NOT", .expected = BinaryOperator::IsNot},
      BinaryCase{.spelling = "+", .expected = BinaryOperator::Add},
      BinaryCase{.spelling = "-", .expected = BinaryOperator::Subtract},
      BinaryCase{.spelling = "*", .expected = BinaryOperator::Multiply},
      BinaryCase{.spelling = "/", .expected = BinaryOperator::Divide},
      BinaryCase{.spelling = "%", .expected = BinaryOperator::Remainder},
      BinaryCase{.spelling = "<<", .expected = BinaryOperator::LeftShift},
      BinaryCase{.spelling = ">>", .expected = BinaryOperator::RightShift},
      BinaryCase{.spelling = "&", .expected = BinaryOperator::BitwiseAnd},
      BinaryCase{.spelling = "|", .expected = BinaryOperator::BitwiseOr},
      BinaryCase{.spelling = "||", .expected = BinaryOperator::Concatenate},
      BinaryCase{.spelling = "LIKE", .expected = BinaryOperator::Like},
      BinaryCase{.spelling = "NOT LIKE", .expected = BinaryOperator::NotLike},
      BinaryCase{.spelling = "GLOB", .expected = BinaryOperator::Glob},
      BinaryCase{.spelling = "NOT GLOB", .expected = BinaryOperator::NotGlob},
      BinaryCase{.spelling = "REGEXP", .expected = BinaryOperator::Regexp},
      BinaryCase{.spelling = "NOT REGEXP", .expected = BinaryOperator::NotRegexp},
      BinaryCase{.spelling = "MATCH", .expected = BinaryOperator::Match},
      BinaryCase{.spelling = "NOT MATCH", .expected = BinaryOperator::NotMatch},
  };

  for (const BinaryCase& test_case : binary_cases) {
    SCOPED_TRACE(test_case.spelling);
    const std::string sql = "SELECT a " + std::string{test_case.spelling} + " b";
    const ParseOutput output = ParseOrThrow(sql);
    const auto& binary = std::get<BinaryExpression>(ResultExpression(RequiredTree(output)).payload);
    EXPECT_EQ(test_case.expected, binary.op);
    EXPECT_EQ(test_case.spelling, SpanText(RequiredTree(output), binary.operator_span));
  }

  struct UnaryCase {
    std::string_view spelling;
    UnaryOperator expected;
  };
  constexpr std::array unary_cases{
      UnaryCase{.spelling = "+", .expected = UnaryOperator::Positive},
      UnaryCase{.spelling = "-", .expected = UnaryOperator::Negative},
      UnaryCase{.spelling = "~", .expected = UnaryOperator::BitwiseNot},
      UnaryCase{.spelling = "NOT ", .expected = UnaryOperator::Not},
  };
  for (const UnaryCase& test_case : unary_cases) {
    SCOPED_TRACE(test_case.spelling);
    const std::string sql = "SELECT " + std::string{test_case.spelling} + "a";
    const ParseOutput output = ParseOrThrow(sql);
    const auto& unary = std::get<UnaryExpression>(ResultExpression(RequiredTree(output)).payload);
    EXPECT_EQ(test_case.expected, unary.op);
  }
}

TEST(Parser, ParsesFunctionsCollationAndParentheses) {
  const ParseOutput output =
      ParseOrThrow("SELECT f(), count(*), f(ALL a), f(DISTINCT a), (a COLLATE nocase)");
  const SyntaxTree& tree = RequiredTree(output);

  const auto& empty =
      std::get<FunctionCallExpression>(tree.expression(FindExpression(tree, "f()")).payload);
  EXPECT_TRUE(empty.arguments.empty());
  EXPECT_FALSE(empty.distinct);

  const auto& star =
      std::get<FunctionCallExpression>(tree.expression(FindExpression(tree, "count(*)")).payload);
  ASSERT_EQ(1U, star.arguments.size());
  EXPECT_TRUE(
      std::holds_alternative<WildcardExpression>(tree.expression(star.arguments[0]).payload));

  const auto& all =
      std::get<FunctionCallExpression>(tree.expression(FindExpression(tree, "f(ALL a)")).payload);
  EXPECT_FALSE(all.distinct);
  const auto& distinct = std::get<FunctionCallExpression>(
      tree.expression(FindExpression(tree, "f(DISTINCT a)")).payload);
  EXPECT_TRUE(distinct.distinct);

  const auto& parenthesized = std::get<ParenthesizedExpression>(
      tree.expression(FindExpression(tree, "(a COLLATE nocase)")).payload);
  const auto& collate = std::get<CollateExpression>(tree.expression(parenthesized.inner).payload);
  EXPECT_EQ("COLLATE", SpanText(tree, collate.keyword));
  EXPECT_EQ("nocase", SpanText(tree, collate.collation));
}

TEST(Parser, ParsesAggregateClausesAndFunctionModifiers) {
  const ParseOutput output = ParseOrThrow(
      "SELECT group_concat(DISTINCT x ORDER BY y DESC NULLS LAST) FILTER (WHERE z) "
      "FROM t WHERE w GROUP BY g,h COLLATE nocase HAVING count(ORDER BY q)>0");
  const SyntaxTree& tree = RequiredTree(output);
  const SelectCore& core = FirstSelectCore(tree);
  ASSERT_EQ(2U, core.group_by.size());
  EXPECT_EQ("g", SpanText(tree, tree.expression(core.group_by[0]).span));
  EXPECT_EQ("h COLLATE nocase", SpanText(tree, tree.expression(core.group_by[1]).span));
  ASSERT_TRUE(core.having.has_value());
  EXPECT_EQ("count(ORDER BY q)>0", SpanText(tree, tree.expression(*core.having).span));

  const ExpressionId aggregate_id =
      FindExpression(tree, "group_concat(DISTINCT x ORDER BY y DESC NULLS LAST) FILTER (WHERE z)");
  const auto& aggregate = std::get<FunctionCallExpression>(tree.expression(aggregate_id).payload);
  EXPECT_TRUE(aggregate.distinct);
  ASSERT_EQ(1U, aggregate.arguments.size());
  EXPECT_EQ("x", SpanText(tree, tree.expression(aggregate.arguments[0]).span));
  ASSERT_EQ(1U, aggregate.order_by.size());
  EXPECT_EQ("y DESC NULLS LAST", SpanText(tree, aggregate.order_by[0].span));
  EXPECT_EQ(SortOrder::Descending, aggregate.order_by[0].order);
  EXPECT_EQ(NullOrder::Last, aggregate.order_by[0].null_order);
  ASSERT_TRUE(aggregate.filter.has_value());
  EXPECT_EQ("z", SpanText(tree, tree.expression(*aggregate.filter).span));

  const ExpressionId count_id = FindExpression(tree, "count(ORDER BY q)");
  const auto& count = std::get<FunctionCallExpression>(tree.expression(count_id).payload);
  EXPECT_TRUE(count.arguments.empty());
  ASSERT_EQ(1U, count.order_by.size());
  EXPECT_EQ("q", SpanText(tree, tree.expression(count.order_by[0].expression).span));
  EXPECT_FALSE(count.filter.has_value());
}

TEST(Parser, PreservesZeroArgumentOrderingStarFiltersAndCompoundArmClauses) {
  const ParseOutput functions = ParseOrThrow(
      "SELECT f(ORDER BY x),f(ALL ORDER BY y),f(DISTINCT ORDER BY z),"
      "count(*) FILTER (WHERE keep)");
  const SyntaxTree& function_tree = RequiredTree(functions);

  const auto& ordinary = std::get<FunctionCallExpression>(
      function_tree.expression(FindExpression(function_tree, "f(ORDER BY x)")).payload);
  EXPECT_TRUE(ordinary.arguments.empty());
  EXPECT_FALSE(ordinary.distinct);
  ASSERT_EQ(1U, ordinary.order_by.size());

  const auto& all = std::get<FunctionCallExpression>(
      function_tree.expression(FindExpression(function_tree, "f(ALL ORDER BY y)")).payload);
  EXPECT_TRUE(all.arguments.empty());
  EXPECT_FALSE(all.distinct);
  ASSERT_EQ(1U, all.order_by.size());

  const auto& distinct = std::get<FunctionCallExpression>(
      function_tree.expression(FindExpression(function_tree, "f(DISTINCT ORDER BY z)")).payload);
  EXPECT_TRUE(distinct.arguments.empty());
  EXPECT_TRUE(distinct.distinct);
  ASSERT_EQ(1U, distinct.order_by.size());

  const auto& star = std::get<FunctionCallExpression>(
      function_tree.expression(FindExpression(function_tree, "count(*) FILTER (WHERE keep)"))
          .payload);
  ASSERT_EQ(1U, star.arguments.size());
  EXPECT_TRUE(std::holds_alternative<WildcardExpression>(
      function_tree.expression(star.arguments[0]).payload));
  ASSERT_TRUE(star.filter.has_value());
  EXPECT_EQ("keep", SpanText(function_tree, function_tree.expression(*star.filter).span));

  const ParseOutput compound = ParseOrThrow(
      "SELECT a GROUP BY g HAVING h "
      "UNION ALL SELECT b GROUP BY q HAVING r ORDER BY 1");
  const SyntaxTree& compound_tree = RequiredTree(compound);
  const SelectStatement& select = Select(compound_tree);
  const auto& first = std::get<SelectCore>(select.first);
  ASSERT_EQ(1U, first.group_by.size());
  ASSERT_TRUE(first.having.has_value());
  ASSERT_EQ(1U, select.compounds.size());
  const auto& second = std::get<SelectCore>(select.compounds[0].core);
  ASSERT_EQ(1U, second.group_by.size());
  ASSERT_TRUE(second.having.has_value());
  ASSERT_EQ(1U, select.order_by.size());
}

TEST(Parser, RejectsAQuantifiedFunctionWildcard) {
  ParseResult result = ParseOne(Utf8View{"SELECT f(ALL *)"});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, result.error().code);
  EXPECT_EQ(TokenKind::Asterisk, result.error().actual);
  EXPECT_EQ(ParseExpectation::Expression, result.error().expected);

  ParseResult malformed_order = ParseOne(Utf8View{"SELECT f(ORDER)"});
  ASSERT_FALSE(malformed_order.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, malformed_order.error().code);
  EXPECT_EQ(TokenKind::Order, malformed_order.error().actual);
}

TEST(Parser, RejectsMalformedAggregateSyntaxAndDeferredWindows) {
  struct Case {
    std::string_view sql;
    TokenKind actual;
    ParseExpectation expected;
  };
  constexpr std::array cases{
      Case{
          .sql = "SELECT 1 GROUP",
          .actual = TokenKind::EndOfInput,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT 1 GROUP BY",
          .actual = TokenKind::EndOfInput,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT 1 GROUP BY 1,",
          .actual = TokenKind::EndOfInput,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT 1 HAVING",
          .actual = TokenKind::EndOfInput,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT f(ORDER BY)",
          .actual = TokenKind::RightParenthesis,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT f(1 ORDER BY 2,)",
          .actual = TokenKind::RightParenthesis,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT f(* ORDER BY 1)",
          .actual = TokenKind::Order,
          .expected = ParseExpectation::CommaOrRightParenthesis,
      },
      Case{
          .sql = "SELECT f() FILTER ()",
          .actual = TokenKind::RightParenthesis,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT f() FILTER (WHERE)",
          .actual = TokenKind::RightParenthesis,
          .expected = ParseExpectation::Expression,
      },
      Case{
          .sql = "SELECT f() FILTER (WHERE 1",
          .actual = TokenKind::EndOfInput,
          .expected = ParseExpectation::RightParenthesis,
      },
      Case{
          .sql = "SELECT (sum(1)) FILTER (WHERE 1)",
          .actual = TokenKind::Filter,
          .expected = ParseExpectation::EndOfStatement,
      },
      Case{
          .sql = "SELECT sum(1) FILTER (WHERE 1) FILTER (WHERE 1)",
          .actual = TokenKind::Filter,
          .expected = ParseExpectation::EndOfStatement,
      },
      Case{
          .sql = "VALUES(1) GROUP BY 1",
          .actual = TokenKind::Group,
          .expected = ParseExpectation::EndOfStatement,
      },
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const ParseResult parsed = ParseOne(Utf8View{test_case.sql});
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(ParseErrorCode::UnexpectedToken, parsed.error().code);
    EXPECT_EQ(test_case.actual, parsed.error().actual);
    EXPECT_EQ(test_case.expected, parsed.error().expected);
  }

  const ParseOutput filtered_window = ParseOrThrow("SELECT sum(x) FILTER (WHERE x) OVER ()");
  const SyntaxTree& fw_tree = RequiredTree(filtered_window);
  const auto& fw_call = std::get<FunctionCallExpression>(
      fw_tree.expression(FirstSelectCore(fw_tree).result_columns[0].expression).payload);
  EXPECT_TRUE(fw_call.filter.has_value());
  EXPECT_TRUE(fw_call.over.has_value());
}

TEST(Parser, ParsesOwnedCommaCrossSourcesAndPreservesOperatorSpans) {
  const ParseOutput output =
      ParseOrThrow("SELECT a.id FROM main.a AS a, b AS b CROSS JOIN c AS c WHERE a.id");
  const SyntaxTree& tree = RequiredTree(output);
  const SelectCore& core = FirstSelectCore(tree);
  ASSERT_EQ(3U, core.from.size());
  EXPECT_EQ(SourceJoinKind::First, core.from[0].join);
  EXPECT_FALSE(core.from[0].join_span.has_value());
  EXPECT_EQ(SourceJoinKind::Comma, core.from[1].join);
  EXPECT_EQ(",", SpanText(tree, RequiredOptional(core.from[1].join_span)));
  EXPECT_EQ(SourceJoinKind::Cross, core.from[2].join);
  EXPECT_EQ("CROSS JOIN", SpanText(tree, RequiredOptional(core.from[2].join_span)));
  EXPECT_EQ("c", SpanText(tree, core.from[2].name.span));
  EXPECT_EQ("c", SpanText(tree, RequiredOptional(core.from[2].alias)));
}

TEST(Parser, ParsesConditionalJoinOperatorsAndOwnedOnSpans) {
  const ParseOutput output = ParseOrThrow(
      "SELECT a.id FROM a JOIN b ON a.id=b.id "
      "LEFT OUTER JOIN c ON b.id=c.id INNER JOIN d ON d.id=a.id");
  const SyntaxTree& tree = RequiredTree(output);
  const auto& sources = FirstSelectCore(tree).from;
  ASSERT_EQ(4U, sources.size());
  EXPECT_EQ(SourceJoinKind::Inner, sources[1].join);
  EXPECT_EQ("JOIN", SpanText(tree, RequiredOptional(sources[1].join_span)));
  EXPECT_EQ(SourceJoinKind::Left, sources[2].join);
  EXPECT_EQ("LEFT OUTER JOIN", SpanText(tree, RequiredOptional(sources[2].join_span)));
  EXPECT_EQ(SourceJoinKind::Inner, sources[3].join);
  EXPECT_EQ("a.id=b.id", SpanText(tree, tree.expression(RequiredOptional(sources[1].on)).span));
  EXPECT_EQ("b.id=c.id", SpanText(tree, tree.expression(RequiredOptional(sources[2].on)).span));
  EXPECT_EQ("d.id=a.id", SpanText(tree, tree.expression(RequiredOptional(sources[3].on)).span));
  for (const auto& source : sources) {
    if (source.on.has_value()) {
      EXPECT_EQ(source.span.end(), tree.expression(*source.on).span.end());
    }
  }
}

TEST(Parser, PreservesNaturalModifiersAndOrderedUsingNameSpans) {
  const ParseOutput output = ParseOrThrow(
      "SELECT * FROM a LEFT JOIN b USING(\"id\",name,id) "
      "NATURAL LEFT OUTER JOIN c NATURAL CROSS JOIN d");
  const SyntaxTree& tree = RequiredTree(output);
  const auto& sources = FirstSelectCore(tree).from;
  ASSERT_EQ(4U, sources.size());
  const auto& using_clause = RequiredOptional(sources[1].using_clause);
  EXPECT_EQ("USING(\"id\",name,id)", SpanText(tree, using_clause.span));
  ASSERT_EQ(3U, using_clause.columns.size());
  EXPECT_EQ("\"id\"", SpanText(tree, using_clause.columns[0]));
  EXPECT_EQ("name", SpanText(tree, using_clause.columns[1]));
  EXPECT_EQ("id", SpanText(tree, using_clause.columns[2]));
  EXPECT_EQ(using_clause.span.end(), sources[1].span.end());
  EXPECT_TRUE(sources[2].natural);
  EXPECT_EQ(SourceJoinKind::Left, sources[2].join);
  EXPECT_EQ("NATURAL LEFT OUTER JOIN", SpanText(tree, RequiredOptional(sources[2].join_span)));
  EXPECT_TRUE(sources[3].natural);
  EXPECT_EQ(SourceJoinKind::Cross, sources[3].join);
  for (const std::string_view operation : {"JOIN", "INNER JOIN", "LEFT JOIN", "CROSS JOIN", ","}) {
    const auto parsed = ParseOrThrow("SELECT * FROM a " + std::string{operation} + " b USING(id)");
    EXPECT_TRUE(FirstSelectCore(RequiredTree(parsed)).from[1].using_clause.has_value());
  }
  const ParseOptions options{.maximum_columns = 2};
  EXPECT_TRUE(ParseOne(Utf8View{"SELECT 1 FROM a JOIN b USING(x,x)"}, options).has_value());
  const auto excessive = ParseOne(Utf8View{"SELECT 1 FROM a JOIN b USING(x,x,x)"}, options);
  ASSERT_FALSE(excessive.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, excessive.error().code);
}

TEST(Parser, PreservesRightOuterAndNaturalRightOperators) {
  for (const std::string_view operation :
       {"RIGHT JOIN", "RIGHT OUTER JOIN", "NATURAL RIGHT JOIN", "NATURAL RIGHT OUTER JOIN"}) {
    const auto parsed = ParseOrThrow("SELECT * FROM a " + std::string{operation} + " b");
    const SyntaxTree& tree = RequiredTree(parsed);
    const auto& source = FirstSelectCore(tree).from[1];
    EXPECT_EQ(SourceJoinKind::Right, source.join);
    EXPECT_EQ(operation, SpanText(tree, RequiredOptional(source.join_span)));
    EXPECT_EQ(operation.starts_with("NATURAL"), source.natural);
  }
}

TEST(Parser, PreservesFullOuterAndNaturalFullOperators) {
  for (const std::string_view operation :
       {"FULL JOIN", "FULL OUTER JOIN", "NATURAL FULL JOIN", "NATURAL FULL OUTER JOIN"}) {
    const auto parsed = ParseOrThrow("SELECT * FROM a " + std::string{operation} + " b");
    const SyntaxTree& tree = RequiredTree(parsed);
    const auto& source = FirstSelectCore(tree).from[1];
    EXPECT_EQ(SourceJoinKind::Full, source.join);
    EXPECT_EQ(operation, SpanText(tree, RequiredOptional(source.join_span)));
    EXPECT_EQ(operation.starts_with("NATURAL"), source.natural);
    EXPECT_TRUE(SourceJoinPreservesLeft(source.join));
    EXPECT_TRUE(SourceJoinPreservesRight(source.join));
  }
}

TEST(Parser, RejectsIncompleteAndUnimplementedJoinFormsWithoutAPrefix) {
  const std::array malformed{
      "SELECT * FROM a,",
      "SELECT * FROM a CROSS",
      "SELECT * FROM a CROSS b",
      "SELECT * FROM a CROSS JOIN",
      "SELECT * FROM a CROSS JOIN b,",
      "SELECT * FROM a JOIN",
      "SELECT * FROM a INNER b",
      "SELECT * FROM a LEFT",
      "SELECT * FROM a LEFT OUTER",
      "SELECT * FROM a LEFT JOIN",
      "SELECT * FROM a JOIN b ON",
      "SELECT * FROM a JOIN b ON 1 ON 2",
      "SELECT * FROM a LEFT OUTER JOIN b ON WHERE 1",
      "SELECT * FROM a JOIN b USING",
      "SELECT * FROM a JOIN b USING()",
      "SELECT * FROM a JOIN b USING(id,)",
      "SELECT * FROM a JOIN b USING(a.id)",
      "SELECT * FROM a JOIN b USING(id) USING(id)",
      "SELECT * FROM a JOIN b USING(id) ON 1",
      "SELECT * FROM a JOIN b ON 1 USING(id)",
      "SELECT * FROM a NATURAL LEFT",
      "SELECT * FROM a RIGHT",
      "SELECT * FROM a RIGHT OUTER",
      "SELECT * FROM a RIGHT JOIN",
      "SELECT * FROM a FULL",
      "SELECT * FROM a FULL OUTER",
      "SELECT * FROM a FULL JOIN",
  };
  for (const std::string_view sql : malformed) {
    SCOPED_TRACE(sql);
    const auto parsed = ParseOne(Utf8View{sql});
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(ParseErrorCode::UnexpectedToken, parsed.error().code);
  }
  const std::array supported{
      "SELECT * FROM a,(b JOIN c)",
      "SELECT * FROM a CROSS JOIN b INDEXED BY idx",
      "SELECT * FROM (a CROSS JOIN b)",
      "SELECT * FROM t NOT INDEXED",
  };
  for (const std::string_view sql : supported) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(ParseOne(Utf8View{sql}).has_value());
  }
}

TEST(Parser, EnforcesThePinnedSixtyFourSourceLimit) {
  std::string sql = "SELECT 1 FROM t AS t0";
  for (std::size_t index = 1; index < kMaximumSelectSources; ++index) {
    sql += " CROSS JOIN t AS t" + std::to_string(index);
  }
  const auto accepted = ParseOne(Utf8View{sql});
  ASSERT_TRUE(accepted.has_value());
  ASSERT_TRUE(accepted->tree.has_value());
  EXPECT_EQ(kMaximumSelectSources, FirstSelectCore(*accepted->tree).from.size());
  sql += ",t AS last_source";
  const auto rejected = ParseOne(Utf8View{sql});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, rejected.error().code);
}

TEST(Parser, ParsesSelectClausesAndNormalizesLimitForms) {
  const ParseOutput output = ParseOrThrow(
      "SELECT DISTINCT a AS x, b y FROM main.t AS source "
      "WHERE a > 0 LIMIT 10 OFFSET 2;");
  const SyntaxTree& tree = RequiredTree(output);
  const SelectStatement& select = Select(tree);
  const SelectCore& core = FirstSelectCore(tree);
  EXPECT_EQ(SelectQuantifier::Distinct, core.quantifier);
  ASSERT_EQ(2U, core.result_columns.size());
  ASSERT_TRUE(core.result_columns[0].alias.has_value());
  ASSERT_TRUE(core.result_columns[1].alias.has_value());
  EXPECT_EQ("x", SpanText(tree, RequiredOptional(core.result_columns[0].alias)));
  EXPECT_EQ("y", SpanText(tree, RequiredOptional(core.result_columns[1].alias)));
  ASSERT_EQ(1U, core.from.size());
  const TableSource& source = core.from.front();
  ASSERT_EQ(2U, source.name.parts.size());
  EXPECT_EQ("source", SpanText(tree, RequiredOptional(source.alias)));
  ASSERT_TRUE(core.where.has_value());
  EXPECT_EQ("a > 0", SpanText(tree, tree.expression(RequiredOptional(core.where)).span));
  ASSERT_TRUE(select.limit.has_value());
  const LimitClause& limit = RequiredOptional(select.limit);
  EXPECT_EQ(LimitSyntax::OffsetKeyword, limit.syntax);
  EXPECT_EQ("10", SpanText(tree, tree.expression(limit.limit).span));
  EXPECT_EQ("2", SpanText(tree, tree.expression(RequiredOptional(limit.offset)).span));

  const ParseOutput comma_output = ParseOrThrow("SELECT ALL 1 LIMIT 2, 3");
  const SyntaxTree& comma_tree = RequiredTree(comma_output);
  const LimitClause& comma_limit = RequiredOptional(Select(comma_tree).limit);
  EXPECT_EQ(SelectQuantifier::All, FirstSelectCore(comma_tree).quantifier);
  EXPECT_EQ(LimitSyntax::Comma, comma_limit.syntax);
  EXPECT_EQ("3", SpanText(comma_tree, comma_tree.expression(comma_limit.limit).span));
  EXPECT_EQ("2",
            SpanText(comma_tree, comma_tree.expression(RequiredOptional(comma_limit.offset)).span));
}

TEST(Parser, ParsesValuesAndCompoundSelectStatements) {
  const ParseOutput output = ParseOrThrow(
      "VALUES(1,'a'),(2,'b') "
      "UNION ALL SELECT DISTINCT 3 AS x "
      "EXCEPT SELECT 4 ORDER BY x DESC LIMIT 2 OFFSET 1");
  const SyntaxTree& tree = RequiredTree(output);
  const SelectStatement& select = Select(tree);
  EXPECT_EQ(
      "VALUES(1,'a'),(2,'b') UNION ALL SELECT DISTINCT 3 AS x "
      "EXCEPT SELECT 4 ORDER BY x DESC LIMIT 2 OFFSET 1",
      SpanText(tree, select.span));

  const auto& values = std::get<ValuesCore>(select.first);
  EXPECT_EQ("VALUES(1,'a'),(2,'b')", SpanText(tree, values.span));
  ASSERT_EQ(2U, values.rows.size());
  ASSERT_EQ(2U, values.rows[0].size());
  ASSERT_EQ(2U, values.rows[1].size());
  EXPECT_EQ("1", SpanText(tree, tree.expression(values.rows[0][0]).span));
  EXPECT_EQ("'a'", SpanText(tree, tree.expression(values.rows[0][1]).span));
  EXPECT_EQ("2", SpanText(tree, tree.expression(values.rows[1][0]).span));
  EXPECT_EQ("'b'", SpanText(tree, tree.expression(values.rows[1][1]).span));

  ASSERT_EQ(2U, select.compounds.size());
  EXPECT_EQ(CompoundOperator::UnionAll, select.compounds[0].operation);
  EXPECT_EQ("UNION ALL SELECT DISTINCT 3 AS x", SpanText(tree, select.compounds[0].span));
  const auto& middle = std::get<SelectCore>(select.compounds[0].core);
  EXPECT_EQ(SelectQuantifier::Distinct, middle.quantifier);
  ASSERT_EQ(1U, middle.result_columns.size());
  EXPECT_EQ("x", SpanText(tree, RequiredOptional(middle.result_columns[0].alias)));

  EXPECT_EQ(CompoundOperator::Except, select.compounds[1].operation);
  EXPECT_EQ("EXCEPT SELECT 4", SpanText(tree, select.compounds[1].span));
  const auto& right = std::get<SelectCore>(select.compounds[1].core);
  ASSERT_EQ(1U, right.result_columns.size());
  EXPECT_EQ("4", SpanText(tree, right.result_columns[0].span));

  ASSERT_EQ(1U, select.order_by.size());
  EXPECT_EQ("x DESC", SpanText(tree, select.order_by[0].span));
  ASSERT_TRUE(select.limit.has_value());
  EXPECT_EQ("2", SpanText(tree, tree.expression(select.limit->limit).span));
  EXPECT_EQ("1", SpanText(tree, tree.expression(RequiredOptional(select.limit->offset)).span));

  EXPECT_TRUE(ParseOne(Utf8View{"VALUES(1),(2,3)"}).has_value());

  const ParseOutput mixed = ParseOrThrow("SELECT 1 UNION SELECT 2 INTERSECT SELECT 3");
  const SelectStatement& mixed_select = Select(RequiredTree(mixed));
  ASSERT_EQ(2U, mixed_select.compounds.size());
  EXPECT_EQ(CompoundOperator::Union, mixed_select.compounds[0].operation);
  EXPECT_EQ(CompoundOperator::Intersect, mixed_select.compounds[1].operation);

  const std::string tailed = "VALUES(1),(2); SELECT 3";
  ParseResult first_statement = ParseOne(Utf8View{tailed});
  ASSERT_TRUE(first_statement.has_value()) << ParseErrorMessage(first_statement.error());
  EXPECT_EQ(tailed.find(';') + 1U, first_statement->next_offset.value());
}

TEST(Parser, RejectsMalformedAndMisplacedCompoundClauses) {
  struct Case {
    std::string_view sql;
    TokenKind actual;
  };
  constexpr std::array cases{
      Case{.sql = "VALUES", .actual = TokenKind::EndOfInput},
      Case{.sql = "VALUES()", .actual = TokenKind::RightParenthesis},
      Case{.sql = "VALUES(1),", .actual = TokenKind::EndOfInput},
      Case{.sql = "SELECT 1 UNION", .actual = TokenKind::EndOfInput},
      Case{.sql = "SELECT 1 UNION DISTINCT SELECT 2", .actual = TokenKind::Distinct},
      Case{.sql = "SELECT 1 ORDER BY 1 UNION SELECT 2", .actual = TokenKind::Union},
      Case{.sql = "SELECT 1 LIMIT 1 EXCEPT SELECT 2", .actual = TokenKind::Except},
      Case{.sql = "VALUES(1) ORDER BY 1", .actual = TokenKind::Order},
      Case{.sql = "SELECT 1 UNION VALUES(2) LIMIT 1", .actual = TokenKind::Limit},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const ParseResult result = ParseOne(Utf8View{test_case.sql});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ParseErrorCode::UnexpectedToken, result.error().code);
    EXPECT_EQ(test_case.actual, result.error().actual);
  }
}

TEST(Parser, EnforcesCompoundAndValuesResourceLimitsWithoutRowRecursion) {
  const ParseResult no_terms =
      ParseOne(Utf8View{"SELECT 1"}, ParseOptions{.maximum_compound_terms = 0});
  ASSERT_FALSE(no_terms.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, no_terms.error().code);

  const ParseResult too_many_terms = ParseOne(Utf8View{"SELECT 1 UNION SELECT 2 EXCEPT SELECT 3"},
                                              ParseOptions{.maximum_compound_terms = 2});
  ASSERT_FALSE(too_many_terms.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, too_many_terms.error().code);
  EXPECT_EQ(TokenKind::Except, too_many_terms.error().actual);

  const ParseResult too_many_values =
      ParseOne(Utf8View{"VALUES(1,2)"}, ParseOptions{.maximum_columns = 1});
  ASSERT_FALSE(too_many_values.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, too_many_values.error().code);

  std::string many_rows{"VALUES"};
  for (std::size_t index = 0; index < 1'000U; ++index) {
    many_rows.append(index == 0U ? "(" : ",(");
    many_rows.append(std::to_string(index));
    many_rows.push_back(')');
  }
  const ParseResult iterative =
      ParseOne(Utf8View{many_rows}, ParseOptions{.maximum_compound_terms = 1});
  ASSERT_TRUE(iterative.has_value()) << ParseErrorMessage(iterative.error());
  ASSERT_TRUE(iterative->tree.has_value());
  EXPECT_EQ(1'000U, std::get<ValuesCore>(Select(*iterative->tree).first).rows.size());

  std::string maximum_terms{"SELECT 0"};
  for (std::size_t index = 1; index < 500U; ++index) {
    maximum_terms.append(" UNION ALL SELECT ");
    maximum_terms.append(std::to_string(index));
  }
  EXPECT_TRUE(ParseOne(Utf8View{maximum_terms}).has_value());
  maximum_terms.append(" UNION ALL SELECT 500");
  const ParseResult over_default_limit = ParseOne(Utf8View{maximum_terms});
  ASSERT_FALSE(over_default_limit.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, over_default_limit.error().code);
  EXPECT_EQ(TokenKind::Union, over_default_limit.error().actual);
}

TEST(Parser, ParsesOrderByTermsWithDirectionNullPlacementAndLimit) {
  const ParseOutput output = ParseOrThrow(
      "SELECT a AS x,b FROM t WHERE a>0 "
      "ORDER BY x COLLATE nocase DESC NULLS FIRST,+b ASC NULLS LAST "
      "LIMIT 3 OFFSET 1");
  const SyntaxTree& tree = RequiredTree(output);
  const SelectStatement& select = Select(tree);
  ASSERT_EQ(2U, select.order_by.size());

  const OrderingTerm& first = select.order_by[0];
  EXPECT_EQ("x COLLATE nocase DESC NULLS FIRST", SpanText(tree, first.span));
  EXPECT_EQ("x COLLATE nocase", SpanText(tree, tree.expression(first.expression).span));
  EXPECT_EQ(SortOrder::Descending, first.order);
  EXPECT_EQ(NullOrder::First, first.null_order);
  const auto* first_collate =
      std::get_if<CollateExpression>(&tree.expression(first.expression).payload);
  ASSERT_NE(nullptr, first_collate);
  EXPECT_EQ("nocase", SpanText(tree, first_collate->collation));

  const OrderingTerm& second = select.order_by[1];
  EXPECT_EQ("+b ASC NULLS LAST", SpanText(tree, second.span));
  EXPECT_EQ("+b", SpanText(tree, tree.expression(second.expression).span));
  EXPECT_EQ(SortOrder::Ascending, second.order);
  EXPECT_EQ(NullOrder::Last, second.null_order);
  ASSERT_TRUE(select.limit.has_value());
  EXPECT_EQ("3", SpanText(tree, tree.expression(select.limit->limit).span));
  EXPECT_EQ("1", SpanText(tree, tree.expression(RequiredOptional(select.limit->offset)).span));
}

TEST(Parser, RejectsMalformedAndOversizedOrderByLists) {
  struct Case {
    std::string_view sql;
    TokenKind actual;
  };
  constexpr std::array cases{
      Case{.sql = "SELECT 1 ORDER BY", .actual = TokenKind::EndOfInput},
      Case{.sql = "SELECT 1 ORDER BY 1,", .actual = TokenKind::EndOfInput},
      Case{.sql = "SELECT 1 ORDER BY 1 NULLS", .actual = TokenKind::EndOfInput},
      Case{.sql = "SELECT 1 ORDER BY 1 NULLS middle", .actual = TokenKind::Identifier},
  };
  for (const Case& test : cases) {
    const ParseResult parsed = ParseOne(Utf8View{test.sql});
    ASSERT_FALSE(parsed.has_value()) << test.sql;
    EXPECT_EQ(ParseErrorCode::UnexpectedToken, parsed.error().code) << test.sql;
    EXPECT_EQ(test.actual, parsed.error().actual) << test.sql;
  }

  const ParseResult oversized =
      ParseOne(Utf8View{"SELECT 1 ORDER BY 1,2"}, ParseOptions{.maximum_columns = 1});
  ASSERT_FALSE(oversized.has_value());
  EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, oversized.error().code);
  EXPECT_EQ("2", SpanText(Utf8View{"SELECT 1 ORDER BY 1,2"}, oversized.error().span));

  for (const std::string_view sql : {
           "SELECT 1 GROUP BY 1,2",
           "SELECT f(1 ORDER BY 1,2)",
       }) {
    const ParseResult aggregate_oversized =
        ParseOne(Utf8View{sql}, ParseOptions{.maximum_columns = 1});
    ASSERT_FALSE(aggregate_oversized.has_value()) << sql;
    EXPECT_EQ(ParseErrorCode::ResourceLimitExceeded, aggregate_oversized.error().code) << sql;
  }
}

TEST(Parser, TreatsWildcardsAsCompleteResultColumns) {
  struct Case {
    std::string_view sql;
    TokenKind actual;
  };
  constexpr std::array cases{
      Case{.sql = "SELECT * + 1", .actual = TokenKind::Plus},
      Case{.sql = "SELECT * AS x", .actual = TokenKind::As},
      Case{.sql = "SELECT t.* x FROM t", .actual = TokenKind::Identifier},
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    ParseResult result = ParseOne(Utf8View{test_case.sql});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ParseErrorCode::UnexpectedToken, result.error().code);
    EXPECT_EQ(test_case.actual, result.error().actual);
    EXPECT_EQ(ParseExpectation::EndOfStatement, result.error().expected);
  }
}

TEST(Parser, AppliesExactIdentifierClassesAndContextualWindowKeywords) {
  const ParseOutput output =
      ParseOrThrow("SELECT abort, indexed, left, window, over, filter, CURRENT_DATE");
  const SyntaxTree& tree = RequiredTree(output);
  ASSERT_EQ(7U, FirstSelectCore(tree).result_columns.size());
  for (std::size_t index = 0; index < 6U; ++index) {
    EXPECT_TRUE(
        std::holds_alternative<IdentifierExpression>(ResultExpression(tree, index).payload));
  }
  EXPECT_TRUE(std::holds_alternative<LiteralExpression>(ResultExpression(tree, 6U).payload));

  ParseResult indexed_alias = ParseOne(Utf8View{"SELECT 1 INDEXED"});
  ASSERT_FALSE(indexed_alias.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, indexed_alias.error().code);
  EXPECT_EQ(TokenKind::Indexed, indexed_alias.error().actual);
  EXPECT_EQ(ParseExpectation::EndOfStatement, indexed_alias.error().expected);
  EXPECT_EQ(16U, indexed_alias.error().next_offset.value());

  ParseResult indexed_type = ParseOne(Utf8View{"CREATE TABLE t(a INDEXED)"});
  ASSERT_FALSE(indexed_type.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, indexed_type.error().code);
  EXPECT_EQ(TokenKind::Indexed, indexed_type.error().actual);
  EXPECT_EQ(ParseExpectation::CommaOrRightParenthesis, indexed_type.error().expected);

  const ParseOutput over_parsed = ParseOrThrow("SELECT sum(x) OVER ()");
  const SyntaxTree& over_tree = RequiredTree(over_parsed);
  const auto& over_call = std::get<FunctionCallExpression>(
      over_tree.expression(FirstSelectCore(over_tree).result_columns[0].expression).payload);
  ASSERT_TRUE(over_call.over.has_value());
  EXPECT_FALSE(over_call.over->bare_name);

  const ParseOutput win_parsed = ParseOrThrow("SELECT 1 WINDOW w AS ()");
  const SyntaxTree& win_tree = RequiredTree(win_parsed);
  ASSERT_EQ(1U, FirstSelectCore(win_tree).windows.size());
  EXPECT_EQ("w", SpanText(win_tree, FirstSelectCore(win_tree).windows[0].name));
}

TEST(Parser, ParsesWindowSpecificationsFramesAndNamedWindows) {
  const ParseOutput full = ParseOrThrow(
      "SELECT sum(x) FILTER (WHERE x > 0) OVER ("
      "w PARTITION BY a, b ORDER BY c DESC NULLS FIRST "
      "ROWS BETWEEN 1 PRECEDING AND 2 FOLLOWING EXCLUDE TIES), "
      "row_number() OVER w2 "
      "FROM t "
      "WINDOW w AS (PARTITION BY a), w2 AS (w ORDER BY c GROUPS UNBOUNDED PRECEDING EXCLUDE "
      "GROUP)");
  const SyntaxTree& tree = RequiredTree(full);
  const SelectCore& core = FirstSelectCore(tree);
  ASSERT_EQ(2U, core.result_columns.size());
  ASSERT_EQ(2U, core.windows.size());

  const auto& call0 =
      std::get<FunctionCallExpression>(tree.expression(core.result_columns[0].expression).payload);
  ASSERT_TRUE(call0.filter.has_value());
  ASSERT_TRUE(call0.over.has_value());
  EXPECT_FALSE(call0.over->bare_name);
  EXPECT_EQ("w", SpanText(tree, RequiredOptional(call0.over->base_name)));
  EXPECT_EQ(2U, call0.over->partition_by.size());
  ASSERT_EQ(1U, call0.over->order_by.size());
  EXPECT_EQ(SortOrder::Descending, call0.over->order_by[0].order);
  EXPECT_EQ(NullOrder::First, call0.over->order_by[0].null_order);
  ASSERT_TRUE(call0.over->frame.has_value());
  EXPECT_EQ(WindowFrameUnits::Rows, call0.over->frame->units);
  EXPECT_EQ(WindowFrameBoundKind::Preceding, call0.over->frame->start.kind);
  EXPECT_TRUE(call0.over->frame->start.offset.has_value());
  EXPECT_EQ(WindowFrameBoundKind::Following, call0.over->frame->end.kind);
  EXPECT_TRUE(call0.over->frame->end.offset.has_value());
  EXPECT_EQ(WindowFrameExclude::Ties, call0.over->frame->exclude);

  const auto& call1 =
      std::get<FunctionCallExpression>(tree.expression(core.result_columns[1].expression).payload);
  ASSERT_TRUE(call1.over.has_value());
  EXPECT_TRUE(call1.over->bare_name);
  EXPECT_EQ("w2", SpanText(tree, RequiredOptional(call1.over->base_name)));

  EXPECT_EQ("w", SpanText(tree, core.windows[0].name));
  EXPECT_EQ("w2", SpanText(tree, core.windows[1].name));
  ASSERT_TRUE(core.windows[1].specification.frame.has_value());
  EXPECT_EQ(WindowFrameUnits::Groups, core.windows[1].specification.frame->units);
  EXPECT_EQ(WindowFrameBoundKind::UnboundedPreceding,
            core.windows[1].specification.frame->start.kind);
  EXPECT_EQ(WindowFrameBoundKind::CurrentRow, core.windows[1].specification.frame->end.kind);
  EXPECT_EQ(WindowFrameExclude::Group, core.windows[1].specification.frame->exclude);

  // Syntax errors for illegal UNBOUNDED frame bounds.
  EXPECT_FALSE(ParseOne(Utf8View{"SELECT sum(x) OVER (ROWS UNBOUNDED FOLLOWING)"}).has_value());
  EXPECT_FALSE(
      ParseOne(Utf8View{"SELECT sum(x) OVER (ROWS BETWEEN 1 PRECEDING AND UNBOUNDED PRECEDING)"})
          .has_value());
}

TEST(Parser, DistinguishesExplicitAndBareAliasAndTypeNameClasses) {
  const ParseOutput aliases = ParseOrThrow("SELECT 1 AS left, 2 'two'");
  const SyntaxTree& tree = RequiredTree(aliases);
  ASSERT_EQ(2U, FirstSelectCore(tree).result_columns.size());
  EXPECT_EQ("left",
            SpanText(tree, RequiredOptional(FirstSelectCore(tree).result_columns[0].alias)));
  EXPECT_EQ("'two'",
            SpanText(tree, RequiredOptional(FirstSelectCore(tree).result_columns[1].alias)));

  ParseResult bare_join_alias = ParseOne(Utf8View{"SELECT 1 left"});
  ASSERT_FALSE(bare_join_alias.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, bare_join_alias.error().code);
  EXPECT_EQ(TokenKind::JoinKeyword, bare_join_alias.error().actual);
  EXPECT_EQ(ParseExpectation::EndOfStatement, bare_join_alias.error().expected);

  ParseResult join_keyword_type = ParseOne(Utf8View{"CREATE TABLE t(a left)"});
  ASSERT_FALSE(join_keyword_type.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, join_keyword_type.error().code);
  EXPECT_EQ(TokenKind::JoinKeyword, join_keyword_type.error().actual);
  EXPECT_EQ(ParseExpectation::CommaOrRightParenthesis, join_keyword_type.error().expected);
}

TEST(Parser, GivesSpecialExpressionKeywordsPriorityOverFallbackNames) {
  ParseResult current_time_call = ParseOne(Utf8View{"SELECT current_date()"});
  ASSERT_FALSE(current_time_call.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, current_time_call.error().code);
  EXPECT_EQ(TokenKind::LeftParenthesis, current_time_call.error().actual);
  EXPECT_EQ(ParseExpectation::EndOfStatement, current_time_call.error().expected);

  ParseResult qualified_current = ParseOne(Utf8View{"SELECT CURRENT_DATE.x"});
  ASSERT_FALSE(qualified_current.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, qualified_current.error().code);
  EXPECT_EQ(TokenKind::Dot, qualified_current.error().actual);

  ParseResult cast_name = ParseOne(Utf8View{"SELECT cast;"});
  ASSERT_FALSE(cast_name.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, cast_name.error().code);
  EXPECT_EQ(TokenKind::Semicolon, cast_name.error().actual);
  EXPECT_EQ(ParseExpectation::Expression, cast_name.error().expected);

  ParseResult raise_name = ParseOne(Utf8View{"SELECT raise;"});
  ASSERT_FALSE(raise_name.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, raise_name.error().code);
  EXPECT_EQ(TokenKind::Semicolon, raise_name.error().actual);
}

TEST(Parser, MapsDefaultProductionsWithoutPrematureNameResolution) {
  const ParseOutput output = ParseOrThrow(
      "CREATE TABLE t("
      "a DEFAULT true, b DEFAULT false, c DEFAULT word, "
      "d DEFAULT -1, e DEFAULT (1 + 2))");
  const SyntaxTree& tree = RequiredTree(output);
  const CreateTableStatement& table = CreateTable(tree);
  ASSERT_EQ(5U, table.columns.size());

  const auto default_expression = [&](std::size_t column_index) {
    const auto& constraint =
        std::get<DefaultColumnConstraint>(table.columns[column_index].constraints.at(0).payload);
    return constraint.expression;
  };

  const auto& true_literal =
      std::get<LiteralExpression>(tree.expression(default_expression(0)).payload);
  const auto& false_literal =
      std::get<LiteralExpression>(tree.expression(default_expression(1)).payload);
  const auto& word_literal =
      std::get<LiteralExpression>(tree.expression(default_expression(2)).payload);
  EXPECT_EQ(LiteralKind::True, true_literal.kind);
  EXPECT_EQ(LiteralKind::False, false_literal.kind);
  EXPECT_EQ(LiteralKind::String, word_literal.kind);
  EXPECT_EQ("word", SpanText(tree, word_literal.token));

  const auto& negative = std::get<UnaryExpression>(tree.expression(default_expression(3)).payload);
  EXPECT_EQ(UnaryOperator::Negative, negative.op);
  const auto& parenthesized =
      std::get<ParenthesizedExpression>(tree.expression(default_expression(4)).payload);
  EXPECT_TRUE(
      std::holds_alternative<BinaryExpression>(tree.expression(parenthesized.inner).payload));
}

TEST(Parser, ParsesCreateTableConstraintsTypesAndOptions) {
  const std::string sql =
      "CREATE TEMP TABLE IF NOT EXISTS main.t ("
      "id INTEGER CONSTRAINT pk PRIMARY KEY DESC ON CONFLICT REPLACE AUTOINCREMENT, "
      "name VARCHAR(10, 2) NULL ON CONFLICT ABORT "
      "NOT NULL ON CONFLICT FAIL UNIQUE ON CONFLICT IGNORE "
      "COLLATE nocase CHECK (name != ''), "
      "CONSTRAINT table_pk PRIMARY KEY (id AUTOINCREMENT) ON CONFLICT ROLLBACK, "
      "CONSTRAINT uq UNIQUE (name COLLATE binary DESC) ON CONFLICT FAIL, "
      "CHECK (id > 0) ON CONFLICT IGNORE"
      ") WITHOUT ROWID, STRICT;";
  const ParseOutput output = ParseOrThrow(sql);
  const SyntaxTree& tree = RequiredTree(output);
  const CreateTableStatement& table = CreateTable(tree);
  EXPECT_TRUE(table.temporary);
  EXPECT_TRUE(table.if_not_exists);
  EXPECT_TRUE(table.without_rowid);
  EXPECT_TRUE(table.strict);
  ASSERT_EQ(2U, table.name.parts.size());
  ASSERT_EQ(2U, table.columns.size());
  EXPECT_EQ("INTEGER", SpanText(tree, RequiredOptional(table.columns[0].type_name)));
  EXPECT_EQ("VARCHAR(10, 2)", SpanText(tree, RequiredOptional(table.columns[1].type_name)));

  ASSERT_EQ(1U, table.columns[0].constraints.size());
  const ColumnConstraint& primary_constraint = table.columns[0].constraints[0];
  EXPECT_EQ("pk", SpanText(tree, RequiredOptional(primary_constraint.name)));
  const auto& primary = std::get<PrimaryKeyColumnConstraint>(primary_constraint.payload);
  EXPECT_EQ(SortOrder::Descending, primary.order);
  EXPECT_EQ(ConflictAction::Replace, primary.conflict);
  EXPECT_TRUE(primary.autoincrement);

  ASSERT_EQ(5U, table.columns[1].constraints.size());
  EXPECT_EQ(ConflictAction::Abort,
            std::get<NullColumnConstraint>(table.columns[1].constraints[0].payload).conflict);
  EXPECT_EQ(ConflictAction::Fail,
            std::get<NotNullColumnConstraint>(table.columns[1].constraints[1].payload).conflict);
  EXPECT_EQ(ConflictAction::Ignore,
            std::get<UniqueColumnConstraint>(table.columns[1].constraints[2].payload).conflict);
  EXPECT_EQ(
      "nocase",
      SpanText(
          tree,
          std::get<CollateColumnConstraint>(table.columns[1].constraints[3].payload).collation));
  EXPECT_TRUE(
      std::holds_alternative<CheckColumnConstraint>(table.columns[1].constraints[4].payload));

  ASSERT_EQ(3U, table.constraints.size());
  const auto& table_primary = std::get<PrimaryKeyTableConstraint>(table.constraints[0].payload);
  EXPECT_TRUE(table_primary.autoincrement);
  EXPECT_EQ(ConflictAction::Rollback, table_primary.conflict);
  const auto& unique = std::get<UniqueTableConstraint>(table.constraints[1].payload);
  ASSERT_EQ(1U, unique.terms.size());
  EXPECT_EQ("binary", SpanText(tree, RequiredOptional(unique.terms[0].collation)));
  EXPECT_EQ(SortOrder::Descending, unique.terms[0].order);
  EXPECT_EQ(ConflictAction::Fail, unique.conflict);
  EXPECT_TRUE(std::holds_alternative<CheckTableConstraint>(table.constraints[2].payload));
}

TEST(Parser, ParsesCreateIndexTermsAndPartialPredicate) {
  const ParseOutput output = ParseOrThrow(
      "CREATE UNIQUE INDEX IF NOT EXISTS main.idx ON items "
      "(lower(name) COLLATE nocase DESC, id + 1 ASC) WHERE active = true;");
  const SyntaxTree& tree = RequiredTree(output);
  const CreateIndexStatement& index = CreateIndex(tree);
  EXPECT_TRUE(index.unique);
  EXPECT_TRUE(index.if_not_exists);
  ASSERT_EQ(2U, index.name.parts.size());
  ASSERT_EQ(1U, index.table.parts.size());
  ASSERT_EQ(2U, index.terms.size());
  EXPECT_EQ("lower(name)", SpanText(tree, tree.expression(index.terms[0].expression).span));
  EXPECT_EQ("nocase", SpanText(tree, RequiredOptional(index.terms[0].collation)));
  EXPECT_EQ(SortOrder::Descending, index.terms[0].order);
  EXPECT_EQ("id + 1", SpanText(tree, tree.expression(index.terms[1].expression).span));
  EXPECT_EQ(SortOrder::Ascending, index.terms[1].order);
  ASSERT_TRUE(index.where.has_value());
  const ExpressionId where = RequiredOptional(index.where);
  EXPECT_EQ("active = true", SpanText(tree, tree.expression(where).span));
  const auto& predicate = std::get<BinaryExpression>(tree.expression(where).payload);
  EXPECT_TRUE(
      std::holds_alternative<IdentifierExpression>(tree.expression(predicate.right).payload));
}

TEST(Parser, ExtractsOnlyTheFinalIndexedTermCollation) {
  const ParseOutput output = ParseOrThrow(
      "CREATE INDEX idx ON t("
      "a COLLATE nocase + b, "
      "a COLLATE nocase COLLATE binary)");
  const SyntaxTree& tree = RequiredTree(output);
  const CreateIndexStatement& index = CreateIndex(tree);
  ASSERT_EQ(2U, index.terms.size());

  EXPECT_FALSE(index.terms[0].collation.has_value());
  const auto& addition =
      std::get<BinaryExpression>(tree.expression(index.terms[0].expression).payload);
  EXPECT_TRUE(std::holds_alternative<CollateExpression>(tree.expression(addition.left).payload));

  EXPECT_EQ("binary", SpanText(tree, RequiredOptional(index.terms[1].collation)));
  const auto& inner_collation =
      std::get<CollateExpression>(tree.expression(index.terms[1].expression).payload);
  EXPECT_EQ("nocase", SpanText(tree, inner_collation.collation));
}

TEST(Parser, ParsesAnalyzeDatabaseTableAndIndexForms) {
  const ParseOutput database_output = ParseOrThrow("ANALYZE");
  const AnalyzeStatement& database = Analyze(RequiredTree(database_output));
  EXPECT_FALSE(database.target.has_value());

  const ParseOutput table_output = ParseOrThrow("ANALYZE items");
  const SyntaxTree& table_tree = RequiredTree(table_output);
  const AnalyzeStatement& table = Analyze(table_tree);
  ASSERT_TRUE(table.target.has_value());
  ASSERT_EQ(1U, table.target->parts.size());
  EXPECT_EQ("items", SpanText(table_tree, table.target->parts[0]));

  const ParseOutput index_output = ParseOrThrow("ANALYZE main.items_name");
  const SyntaxTree& index_tree = RequiredTree(index_output);
  const AnalyzeStatement& index = Analyze(index_tree);
  ASSERT_TRUE(index.target.has_value());
  ASSERT_EQ(2U, index.target->parts.size());
  EXPECT_EQ("main", SpanText(index_tree, index.target->parts[0]));
  EXPECT_EQ("items_name", SpanText(index_tree, index.target->parts[1]));

  const ParseResult invalid = ParseOne(Utf8View{"ANALYZE main.items.extra"});
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, invalid.error().code);
}

TEST(Parser, ReportsDeterministicLexicalAndSyntaxErrorsWithTails) {
  const std::string illegal_sql = "SELECT @ trailing";
  ParseResult illegal = ParseOne(Utf8View{illegal_sql});
  ASSERT_FALSE(illegal.has_value());
  EXPECT_EQ(ParseErrorCode::IllegalToken, illegal.error().code);
  EXPECT_EQ(TokenKind::Illegal, illegal.error().actual);
  EXPECT_EQ(ParseExpectation::None, illegal.error().expected);
  EXPECT_EQ("@", SpanText(Utf8View{illegal_sql}, illegal.error().span));
  EXPECT_EQ(7U, illegal.error().next_offset.value());

  const std::string unexpected_sql = "SELECT 1 SELECT 2";
  ParseResult unexpected = ParseOne(Utf8View{unexpected_sql});
  ASSERT_FALSE(unexpected.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, unexpected.error().code);
  EXPECT_EQ(TokenKind::Select, unexpected.error().actual);
  EXPECT_EQ(ParseExpectation::EndOfStatement, unexpected.error().expected);
  EXPECT_EQ("SELECT", SpanText(Utf8View{unexpected_sql}, unexpected.error().span));
  EXPECT_EQ(15U, unexpected.error().next_offset.value());

  const std::string incomplete_sql = "SELECT (1";
  ParseResult incomplete = ParseOne(Utf8View{incomplete_sql});
  ASSERT_FALSE(incomplete.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, incomplete.error().code);
  EXPECT_EQ(TokenKind::EndOfInput, incomplete.error().actual);
  EXPECT_EQ(ParseExpectation::RightParenthesis, incomplete.error().expected);
  EXPECT_TRUE(incomplete.error().span.empty());
  EXPECT_EQ(incomplete_sql.size(), incomplete.error().next_offset.value());
  EXPECT_EQ("incomplete input", ParseErrorMessage(incomplete.error()));

  const std::string prefixed_sql = " ; /* empty */ ; SELECT 1 SELECT 2";
  ParseResult prefixed = ParseOne(Utf8View{prefixed_sql});
  ASSERT_FALSE(prefixed.has_value());
  const std::size_t second_select = prefixed_sql.rfind("SELECT");
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, prefixed.error().code);
  EXPECT_EQ(TokenKind::Select, prefixed.error().actual);
  EXPECT_EQ(second_select, prefixed.error().span.begin().value());
  EXPECT_EQ(second_select + std::string_view{"SELECT"}.size(), prefixed.error().span.end().value());
  EXPECT_EQ(prefixed.error().span.end(), prefixed.error().next_offset);

  ParseResult incomplete_create = ParseOne(Utf8View{"CREATE;"});
  ASSERT_FALSE(incomplete_create.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, incomplete_create.error().code);
  EXPECT_EQ(TokenKind::Semicolon, incomplete_create.error().actual);

  ParseResult invalid_ddl_tail = ParseOne(Utf8View{"CREATE TABLE t(a) ORDER BY a"});
  ASSERT_FALSE(invalid_ddl_tail.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, invalid_ddl_tail.error().code);
  EXPECT_EQ(TokenKind::Order, invalid_ddl_tail.error().actual);
  EXPECT_EQ(ParseExpectation::EndOfStatement, invalid_ddl_tail.error().expected);

  ParseResult missing_table_option = ParseOne(Utf8View{"CREATE TABLE t(a) WITHOUT;"});
  ASSERT_FALSE(missing_table_option.has_value());
  EXPECT_EQ(ParseErrorCode::UnexpectedToken, missing_table_option.error().code);
  EXPECT_EQ(TokenKind::Semicolon, missing_table_option.error().actual);
  EXPECT_EQ(ParseExpectation::TableOption, missing_table_option.error().expected);
}

TEST(Parser, RejectsRecognizedButUnmodeledSqliteSyntax) {
  struct Case {
    std::string_view sql;
    TokenKind first_unsupported;
  };
  constexpr std::array cases{
      Case{.sql = "SELECT * FROM (SELECT 1) INDEXED BY idx",
           .first_unsupported = TokenKind::Indexed},
      Case{.sql = "SELECT * FROM (SELECT 1) NOT INDEXED", .first_unsupported = TokenKind::Not},
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    ParseResult result = ParseOne(Utf8View{test_case.sql});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ParseErrorCode::UnsupportedSyntax, result.error().code);
    EXPECT_EQ(test_case.first_unsupported, result.error().actual);
    EXPECT_EQ(ParseExpectation::None, result.error().expected);
    EXPECT_EQ(result.error().span.end(), result.error().next_offset);
  }
}

TEST(Parser, EnforcesConstructionDepthWithoutRecursiveDestruction) {
  const auto make_addition = [](std::size_t terms) {
    std::string sql = "SELECT 1";
    for (std::size_t index = 1; index < terms; ++index) {
      sql.append("+1");
    }
    return sql;
  };

  const std::string accepted_sql = make_addition(kMaximumExpressionConstructionDepth);
  const ParseOutput accepted = ParseOrThrow(accepted_sql);
  EXPECT_EQ((2U * kMaximumExpressionConstructionDepth) - 1U,
            RequiredTree(accepted).expressions().size());

  const std::string rejected_sql = make_addition(kMaximumExpressionConstructionDepth + 1U);
  ParseResult rejected = ParseOne(Utf8View{rejected_sql});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ParseErrorCode::ExpressionDepthExceeded, rejected.error().code);
  EXPECT_EQ(TokenKind::Plus, rejected.error().actual);
  EXPECT_EQ(ParseExpectation::None, rejected.error().expected);
}

TEST(Parser, EnforcesConservativeRecursiveParserDepth) {
  const auto make_parentheses = [](std::size_t nesting) {
    std::string sql = "SELECT ";
    sql.append(nesting, '(');
    sql.push_back('1');
    sql.append(nesting, ')');
    return sql;
  };

  const ParseOutput accepted = ParseOrThrow(make_parentheses(kMaximumParserRecursionDepth - 1U));
  EXPECT_TRUE(accepted.tree.has_value());

  const std::string rejected_sql = make_parentheses(kMaximumParserRecursionDepth);
  ParseResult rejected = ParseOne(Utf8View{rejected_sql});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ParseErrorCode::ParserDepthExceeded, rejected.error().code);
  EXPECT_EQ(TokenKind::LeftParenthesis, rejected.error().actual);
  EXPECT_EQ(ParseExpectation::Expression, rejected.error().expected);

  const auto make_ordered_functions = [](std::size_t nesting) {
    std::string sql = "SELECT ";
    for (std::size_t index = 0; index < nesting; ++index) {
      sql.append("f(ORDER BY ");
    }
    sql.push_back('1');
    sql.append(nesting, ')');
    return sql;
  };

  const ParseOutput accepted_ordering =
      ParseOrThrow(make_ordered_functions(kMaximumParserRecursionDepth - 1U));
  EXPECT_TRUE(accepted_ordering.tree.has_value());

  const ParseResult rejected_ordering =
      ParseOne(Utf8View{make_ordered_functions(kMaximumParserRecursionDepth)});
  ASSERT_FALSE(rejected_ordering.has_value());
  EXPECT_EQ(ParseErrorCode::ParserDepthExceeded, rejected_ordering.error().code);
  EXPECT_EQ(TokenKind::Integer, rejected_ordering.error().actual);
  EXPECT_EQ(ParseExpectation::Expression, rejected_ordering.error().expected);
}

TEST(Parser, ParsesWithClausesOnSelectValuesSubqueriesAndMutations) {
  {
    const ParseOutput out = ParseOrThrow(
        "WITH RECURSIVE a(x, y) AS MATERIALIZED (SELECT 1, 2), "
        "b AS NOT MATERIALIZED (VALUES (3)) SELECT * FROM a, b");
    ASSERT_TRUE(out.tree.has_value());
    const SelectStatement& select = Select(*out.tree);
    ASSERT_TRUE(select.with_clause.has_value());
    EXPECT_TRUE(select.with_clause->recursive);
    ASSERT_EQ(2U, select.with_clause->expressions.size());
    EXPECT_EQ(2U, select.with_clause->expressions[0].columns.size());
    EXPECT_EQ(CteMaterialization::Materialized, select.with_clause->expressions[0].materialization);
    EXPECT_TRUE(select.with_clause->expressions[1].columns.empty());
    EXPECT_EQ(CteMaterialization::NotMaterialized,
              select.with_clause->expressions[1].materialization);
  }
  for (const std::string_view sql : {
           "WITH c AS (SELECT 1) VALUES (2)",
           "SELECT * FROM (WITH c AS (SELECT 1) SELECT * FROM c) sub",
           "SELECT (WITH c AS (SELECT 1) SELECT * FROM c)",
           "SELECT 1 WHERE 1 IN (WITH c AS (SELECT 1) SELECT * FROM c)",
           "SELECT 1 WHERE EXISTS (WITH c AS (SELECT 1) SELECT * FROM c)",
           "WITH c AS (SELECT 1) INSERT INTO t VALUES ((SELECT * FROM c))",
           "WITH c AS (SELECT 1) UPDATE t SET a = (SELECT * FROM c)",
           "WITH c AS (SELECT 1) DELETE FROM t WHERE a IN (SELECT * FROM c)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(ParseOne(Utf8View{sql}).has_value());
  }
  for (const std::string_view invalid : {
           "WITH SELECT 1",
           "WITH a() AS (SELECT 1) SELECT * FROM a",
           "WITH a AS NOT (SELECT 1) SELECT * FROM a",
           "WITH a AS (SELECT 1) CREATE TABLE t(x INT)",
       }) {
    SCOPED_TRACE(invalid);
    EXPECT_FALSE(ParseOne(Utf8View{invalid}).has_value());
  }
}

TEST(ParserTest, ParsesAlterTableStatements) {
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE main.t RENAME TO t2"});
    ASSERT_TRUE(parsed.has_value());
    ASSERT_TRUE(parsed->tree.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_EQ(2U, alter->table.parts.size());
    EXPECT_TRUE(std::holds_alternative<AlterTableRenameTable>(alter->action));
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t RENAME COLUMN a TO b"});
    ASSERT_TRUE(parsed.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_TRUE(std::holds_alternative<AlterTableRenameColumn>(alter->action));
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t RENAME COLUMN column TO b"});
    ASSERT_TRUE(parsed.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_TRUE(std::holds_alternative<AlterTableRenameColumn>(alter->action));
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t RENAME \"column\" TO b"});
    ASSERT_TRUE(parsed.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_TRUE(std::holds_alternative<AlterTableRenameColumn>(alter->action));
  }
  {
    // Matches SQLite LALR(1): bare COLUMN after RENAME is always shifted as kwcolumn_opt.
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t RENAME column TO b"});
    ASSERT_FALSE(parsed.has_value());
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t ADD CONSTRAINT c CHECK(a > 0)"});
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(ParseErrorCode::UnsupportedSyntax, parsed.error().code);
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t ADD CHECK(a > 0)"});
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(ParseErrorCode::UnsupportedSyntax, parsed.error().code);
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t ADD COLUMN c INT DEFAULT 5 CHECK(c > 0)"});
    ASSERT_TRUE(parsed.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_TRUE(std::holds_alternative<AlterTableAddColumn>(alter->action));
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t ADD d TEXT"});
    ASSERT_TRUE(parsed.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_TRUE(std::holds_alternative<AlterTableAddColumn>(alter->action));
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t DROP COLUMN d"});
    ASSERT_TRUE(parsed.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_TRUE(std::holds_alternative<AlterTableDropColumn>(alter->action));
  }
  {
    auto parsed = ParseOne(Utf8View{"ALTER TABLE t DROP d"});
    ASSERT_TRUE(parsed.has_value());
    const auto* alter = std::get_if<AlterTableStatement>(&parsed->tree->statement());
    ASSERT_NE(alter, nullptr);
    EXPECT_TRUE(std::holds_alternative<AlterTableDropColumn>(alter->action));
  }
  for (const std::string_view invalid : {
           "ALTER VIEW v RENAME TO v2",
           "ALTER TABLE t RENAME",
           "ALTER TABLE t ADD COLUMN",
           "ALTER TABLE t DROP",
       }) {
    SCOPED_TRACE(invalid);
    EXPECT_FALSE(ParseOne(Utf8View{invalid}).has_value());
  }
}

TEST(Parser, ParsesDropTableIndexAndCreateTableAsSelect) {
  {
    auto parsed = ParseOne(Utf8View{"DROP TABLE t"});
    ASSERT_TRUE(parsed.has_value());
    const auto* drop = std::get_if<DropStatement>(&parsed->tree->statement());
    ASSERT_NE(drop, nullptr);
    EXPECT_EQ(drop->kind, DropObjectKind::Table);
    EXPECT_FALSE(drop->if_exists);
  }
  {
    auto parsed = ParseOne(Utf8View{"DROP TABLE IF EXISTS main.t"});
    ASSERT_TRUE(parsed.has_value());
    const auto* drop = std::get_if<DropStatement>(&parsed->tree->statement());
    ASSERT_NE(drop, nullptr);
    EXPECT_EQ(drop->kind, DropObjectKind::Table);
    EXPECT_TRUE(drop->if_exists);
    EXPECT_EQ(drop->name.parts.size(), 2U);
  }
  {
    auto parsed = ParseOne(Utf8View{"DROP INDEX idx"});
    ASSERT_TRUE(parsed.has_value());
    const auto* drop = std::get_if<DropStatement>(&parsed->tree->statement());
    ASSERT_NE(drop, nullptr);
    EXPECT_EQ(drop->kind, DropObjectKind::Index);
    EXPECT_FALSE(drop->if_exists);
  }
  {
    auto parsed = ParseOne(Utf8View{"DROP INDEX IF EXISTS main.idx"});
    ASSERT_TRUE(parsed.has_value());
    const auto* drop = std::get_if<DropStatement>(&parsed->tree->statement());
    ASSERT_NE(drop, nullptr);
    EXPECT_EQ(drop->kind, DropObjectKind::Index);
    EXPECT_TRUE(drop->if_exists);
    EXPECT_EQ(drop->name.parts.size(), 2U);
  }
  {
    auto parsed = ParseOne(Utf8View{"CREATE TABLE t AS SELECT 1, 2"});
    ASSERT_TRUE(parsed.has_value());
    const auto* create = std::get_if<CreateTableStatement>(&parsed->tree->statement());
    ASSERT_NE(create, nullptr);
    EXPECT_FALSE(create->if_not_exists);
    EXPECT_TRUE(create->columns.empty());
    EXPECT_TRUE(create->as_query.has_value());
  }
  {
    auto parsed = ParseOne(Utf8View{
        "CREATE TABLE IF NOT EXISTS main.t AS WITH c(x) AS (VALUES(1),(2)) SELECT * FROM c"});
    ASSERT_TRUE(parsed.has_value());
    const auto* create = std::get_if<CreateTableStatement>(&parsed->tree->statement());
    ASSERT_NE(create, nullptr);
    EXPECT_TRUE(create->if_not_exists);
    EXPECT_TRUE(create->as_query.has_value());
  }
  for (const std::string_view invalid : {
           "DROP TABLE",
           "DROP INDEX",
           "DROP TABLE IF t",
           "DROP INDEX IF idx",
           "CREATE TABLE t(a INT) AS SELECT 1",
           "CREATE TABLE t AS SELECT 1 WITHOUT ROWID",
           "CREATE TABLE t AS SELECT 1 WHERE 1 STRICT",
           "CREATE TABLE t AS",
       }) {
    SCOPED_TRACE(invalid);
    EXPECT_FALSE(ParseOne(Utf8View{invalid}).has_value());
  }
}

TEST(Parser, ParseOneReusingRecyclesMultiCoreAndRecoversFromErrors) {
  SyntaxTree::RecycledStorage storage;
  EXPECT_TRUE(storage.empty());

  for (const std::string_view sql : {
           "SELECT a, b FROM t WHERE id = 1",
           "SELECT t.id, a.name FROM txns t JOIN accounts a ON a.id = t.acct_id "
           "WHERE t.acct_id = 5 ORDER BY t.ts DESC LIMIT 5",
           "WITH sub AS (SELECT acct_id, amount FROM txns WHERE acct_id = 7) "
           "SELECT acct_id, sum(amount), count(*) FROM sub GROUP BY acct_id HAVING count(*) > 0",
       }) {
    SCOPED_TRACE(sql);
    auto fresh = ParseOne(Utf8View{sql});
    ASSERT_TRUE(fresh.has_value());
    ASSERT_TRUE(fresh->tree.has_value());

    auto reused = ParseOneReusing(storage, Utf8View{sql});
    ASSERT_TRUE(reused.has_value());
    ASSERT_TRUE(reused->tree.has_value());
    EXPECT_EQ(fresh->next_offset, reused->next_offset);
    EXPECT_EQ(fresh->tree->source(), reused->tree->source());
    EXPECT_EQ(fresh->tree->expressions().size(), reused->tree->expressions().size());
    EXPECT_EQ(fresh->tree->select_queries().size(), reused->tree->select_queries().size());

    std::move(*reused->tree).ReleaseStorageForReuse(storage);
    EXPECT_FALSE(storage.empty());
  }

  // Parse errors must leave recycled storage usable for subsequent valid queries.
  EXPECT_FALSE(ParseOneReusing(storage, Utf8View{"SELECT FROM WHERE"}).has_value());
  EXPECT_FALSE(ParseOneReusing(storage, Utf8View{"SELECT a FROM t a b"}).has_value());

  auto after_err = ParseOneReusing(storage, Utf8View{"SELECT 1 + 2"});
  ASSERT_TRUE(after_err.has_value());
  ASSERT_TRUE(after_err->tree.has_value());
  EXPECT_EQ("SELECT 1 + 2", after_err->tree->source().bytes());
  std::move(*after_err->tree).ReleaseStorageForReuse(storage);

  // Moving RecycledStorage must leave moved-from storage empty (slot counts zeroed).
  SyntaxTree::RecycledStorage moved_storage = std::move(storage);
  EXPECT_TRUE(storage.empty());
  EXPECT_FALSE(moved_storage.empty());
  moved_storage.Reset();
  EXPECT_TRUE(moved_storage.empty());
}

TEST(ParserTest, LookaheadRingBufferQualifiedNamesAndExpressionFlags) {
  auto simple =
      ParseOne(Utf8View{"SELECT t.id, a.name, main.t.bal, t.* FROM t JOIN a ON a.id = t.id"});
  ASSERT_TRUE(simple.has_value());
  ASSERT_TRUE(simple->tree.has_value());
  EXPECT_FALSE(simple->tree->has_variables());
  EXPECT_FALSE(simple->tree->has_subquery_expressions());
  EXPECT_FALSE(simple->tree->needs_construction_normalization());

  const auto& select = std::get<SelectStatement>(simple->tree->statement());
  const auto& core = std::get<SelectCore>(select.first);
  ASSERT_EQ(4U, core.result_columns.size());
  const auto& c0 = std::get<IdentifierExpression>(
      simple->tree->expression(core.result_columns[0].expression).payload);
  ASSERT_EQ(2U, c0.name.parts.size());
  const auto& c2 = std::get<IdentifierExpression>(
      simple->tree->expression(core.result_columns[2].expression).payload);
  ASSERT_EQ(3U, c2.name.parts.size());
  const auto& c3 = std::get<WildcardExpression>(
      simple->tree->expression(core.result_columns[3].expression).payload);
  ASSERT_TRUE(c3.qualifier.has_value());
  ASSERT_EQ(1U, c3.qualifier->parts.size());

  auto with_param = ParseOne(Utf8View{"SELECT a FROM t WHERE b = ? AND c NOT BETWEEN 1 AND 5"});
  ASSERT_TRUE(with_param.has_value());
  ASSERT_TRUE(with_param->tree.has_value());
  EXPECT_TRUE(with_param->tree->has_variables());
  EXPECT_FALSE(with_param->tree->has_subquery_expressions());
  EXPECT_FALSE(with_param->tree->needs_construction_normalization());

  auto with_param_false = ParseOne(Utf8View{"SELECT a FROM t WHERE b = ? AND 0"});
  ASSERT_TRUE(with_param_false.has_value());
  ASSERT_TRUE(with_param_false->tree.has_value());
  EXPECT_TRUE(with_param_false->tree->has_variables());
  EXPECT_FALSE(with_param_false->tree->has_subquery_expressions());
  EXPECT_TRUE(with_param_false->tree->needs_construction_normalization());

  auto with_subq = ParseOne(Utf8View{"SELECT (SELECT 1) FROM t WHERE a NOT IN (1, 2)"});
  ASSERT_TRUE(with_subq.has_value());
  ASSERT_TRUE(with_subq->tree.has_value());
  EXPECT_FALSE(with_subq->tree->has_variables());
  EXPECT_TRUE(with_subq->tree->has_subquery_expressions());
  EXPECT_TRUE(with_subq->tree->needs_construction_normalization());

  // Illegal token directly after an identifier must still fail in ParseExpressionTail.
  auto illegal_tail = ParseOne(Utf8View{"SELECT a @ b FROM t"});
  EXPECT_FALSE(illegal_tail.has_value());
}

TEST(ParserTest, BatchRefillPreservesContextualKeywordsAcrossSixtyFourTokenBoundary) {
  // Position FILTER / OVER / WINDOW across token indices 61..68 so they straddle RefillTokens.
  for (int pad = 28; pad <= 34; ++pad) {
    std::string sql = "SELECT ";
    for (int i = 0; i < pad; ++i) {
      sql += "c" + std::to_string(i) + ", ";
    }
    sql +=
        "COUNT(*) FILTER (WHERE x > 0) OVER (PARTITION BY p ORDER BY o "
        "GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE TIES) FROM t "
        "WINDOW w AS (ORDER BY o); SELECT 1;";
    auto parsed = ParseOne(Utf8View{sql});
    ASSERT_TRUE(parsed.has_value()) << "pad=" << pad;
    ASSERT_TRUE(parsed->tree.has_value()) << "pad=" << pad;
    const auto& select = std::get<SelectStatement>(parsed->tree->statement());
    const auto& core = std::get<SelectCore>(select.first);
    EXPECT_EQ(static_cast<std::size_t>(pad) + 1U, core.result_columns.size());
    EXPECT_EQ(1U, core.windows.size());
    ASSERT_LT(parsed->next_offset.value(), sql.size());
    auto second = ParseOne(Utf8View{std::string_view{sql}.substr(parsed->next_offset.value())});
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(second->tree.has_value());
  }

  // Contextual keywords immediately before ';' and EOF remain valid unquoted identifiers.
  for (const std::string_view kw_sql :
       {"SELECT window;", "SELECT over;", "SELECT filter;", "SELECT window", "SELECT over"}) {
    auto res = ParseOne(Utf8View{kw_sql});
    ASSERT_TRUE(res.has_value()) << kw_sql;
    ASSERT_TRUE(res->tree.has_value()) << kw_sql;
  }

  // CREATE TRIGGER > 64 tokens with internal semicolons and contextual keywords straddling batch
  // refill boundaries must parse cleanly as a single statement.
  std::string trig_sql = "CREATE TRIGGER tr AFTER INSERT ON t BEGIN ";
  for (int i = 0; i < 16; ++i) {
    trig_sql += "INSERT INTO log VALUES (new.a, new.b, " + std::to_string(i) + "); ";
  }
  trig_sql +=
      "INSERT INTO log SELECT COUNT(*) FILTER (WHERE x > 0) OVER (ORDER BY x), 0, 0 "
      "FROM t WINDOW w AS (ORDER BY x); END; SELECT 1;";
  auto trig = ParseOne(Utf8View{trig_sql});
  ASSERT_TRUE(trig.has_value());
  ASSERT_TRUE(trig->tree.has_value());
  ASSERT_TRUE(std::holds_alternative<CreateTriggerStatement>(trig->tree->statement()));
  ASSERT_LT(trig->next_offset.value(), trig_sql.size());
  auto after_trig =
      ParseOne(Utf8View{std::string_view{trig_sql}.substr(trig->next_offset.value())});
  ASSERT_TRUE(after_trig.has_value());
  ASSERT_TRUE(after_trig->tree.has_value());
}

TEST(ParserTest, SingleBatchPrefixExplainRebaseAndFastFunctionPaths) {
  // Leading semicolons, comments, whitespace, and EXPLAIN / EXPLAIN QUERY PLAN rebase offsets.
  {
    const std::string_view sql = " ; ; -- lead\n  EXPLAIN QUERY PLAN SELECT 'a'.'b', 'lit' FROM t;";
    auto res = ParseOne(Utf8View{sql});
    ASSERT_TRUE(res.has_value());
    ASSERT_TRUE(res->tree.has_value());
    EXPECT_EQ(ExplainMode::QueryPlan, res->tree->explain_mode());
    EXPECT_EQ(sql.find("SELECT"), res->tree->source_offset().value());
    EXPECT_EQ("SELECT 'a'.'b', 'lit' FROM t;", res->tree->source().bytes());
    EXPECT_EQ(sql.size(), res->next_offset.value());
    const auto& select = std::get<SelectStatement>(res->tree->statement());
    const auto& core = std::get<SelectCore>(select.first);
    ASSERT_EQ(2U, core.result_columns.size());
    EXPECT_TRUE(std::holds_alternative<IdentifierExpression>(
        res->tree->expression(core.result_columns[0].expression).payload));
    EXPECT_TRUE(std::holds_alternative<LiteralExpression>(
        res->tree->expression(core.result_columns[1].expression).payload));
  }

  // Malformed EXPLAIN prefixes return exact error codes, actual tokens, and offsets.
  struct ExplainErrorCase {
    std::string_view sql;
    ParseErrorCode code;
    TokenKind actual;
    std::size_t begin;
    std::size_t end;
  };
  for (const ExplainErrorCase& tc : std::initializer_list<ExplainErrorCase>{
           {"EXPLAIN", ParseErrorCode::UnexpectedToken, TokenKind::EndOfInput, 7U, 7U},
           {"EXPLAIN ;", ParseErrorCode::UnexpectedToken, TokenKind::Semicolon, 8U, 9U},
           {"EXPLAIN EXPLAIN SELECT 1", ParseErrorCode::UnexpectedToken, TokenKind::Explain, 8U,
            15U},
           {"EXPLAIN QUERY SELECT 1", ParseErrorCode::UnexpectedToken, TokenKind::Select, 14U, 20U},
           {"EXPLAIN @", ParseErrorCode::IllegalToken, TokenKind::Illegal, 8U, 9U},
           {"EXPLAIN QUERY @", ParseErrorCode::IllegalToken, TokenKind::Illegal, 14U, 15U},
           {"EXPLAIN QUERY PLAN @", ParseErrorCode::IllegalToken, TokenKind::Illegal, 19U, 20U},
           {"EXPLAIN QUERY PLAN ;", ParseErrorCode::UnexpectedToken, TokenKind::Semicolon, 19U,
            20U},
       }) {
    SCOPED_TRACE(tc.sql);
    auto res = ParseOne(Utf8View{tc.sql});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(tc.code, res.error().code);
    EXPECT_EQ(tc.actual, res.error().actual);
    EXPECT_EQ(ByteOffset{tc.begin}, res.error().span.begin());
    EXPECT_EQ(ByteOffset{tc.end}, res.error().span.end());
    EXPECT_EQ(ByteOffset{tc.begin}, res.error().next_offset);
  }

  // EXPLAIN CREATE TRIGGER with internal semicolons and > 64 tokens across batch boundary.
  {
    std::string sql = "  EXPLAIN CREATE TRIGGER tr AFTER INSERT ON t BEGIN ";
    for (int i = 0; i < 16; ++i) {
      sql += "INSERT INTO log VALUES (new.a, " + std::to_string(i) + "); ";
    }
    sql += "END; SELECT 1;";
    auto res = ParseOne(Utf8View{sql});
    ASSERT_TRUE(res.has_value());
    ASSERT_TRUE(res->tree.has_value());
    EXPECT_EQ(ExplainMode::Bytecode, res->tree->explain_mode());
    EXPECT_TRUE(std::holds_alternative<CreateTriggerStatement>(res->tree->statement()));
    ASSERT_LT(res->next_offset.value(), sql.size());
  }

  // Plain and modifier-bearing function calls straddling the 64-token refill boundary.
  for (int pad = 28; pad <= 33; ++pad) {
    std::string sql = "SELECT ";
    for (int i = 0; i < pad; ++i) {
      sql += "c" + std::to_string(i) + ", ";
    }
    sql += "SUM(x), COUNT(*), SUM(y ORDER BY z) FILTER (WHERE z > 0) FROM t";
    auto res = ParseOne(Utf8View{sql});
    ASSERT_TRUE(res.has_value()) << "pad=" << pad;
    ASSERT_TRUE(res->tree.has_value()) << "pad=" << pad;
    const auto& select = std::get<SelectStatement>(res->tree->statement());
    const auto& core = std::get<SelectCore>(select.first);
    ASSERT_EQ(static_cast<std::size_t>(pad) + 3U, core.result_columns.size());
  }
}

TEST(Parser, IterativeMultiParenthesizedExpressionsPreserveAstSubqueriesTailsAndDepthLimits) {
  // 1. Nested scalar parens with binary tails: ((1) + 2) and (((1) + 2) * 3).
  for (const std::string_view sql : {
           "SELECT ((1) + 2)",
           "SELECT (((1) + 2) * 3)",
           "SELECT ((SELECT 1))",
           "SELECT ((SELECT 1) + 2)",
           "SELECT (((SELECT 1) + 2) * 3)",
       }) {
    auto res = ParseOne(Utf8View{sql});
    ASSERT_TRUE(res.has_value()) << sql;
    ASSERT_TRUE(res->tree.has_value()) << sql;
    EXPECT_EQ(sql.size(), res->next_offset.value());
  }

  // 2. 256-deep nested parenthesized identifier preserves exact 256 ParenthesizedExpression chain.
  {
    std::string deep = "SELECT ";
    deep.append(256U, '(');
    deep += "id";
    deep.append(256U, ')');
    deep += " FROM items WHERE id=?1";
    auto res = ParseOne(Utf8View{deep});
    ASSERT_TRUE(res.has_value());
    ASSERT_TRUE(res->tree.has_value());
    const auto& select = std::get<SelectStatement>(res->tree->statement());
    const auto& core = std::get<SelectCore>(select.first);
    ASSERT_EQ(1U, core.result_columns.size());
    ExpressionId cur = core.result_columns[0].expression;
    std::size_t paren_layers = 0U;
    while (const auto* p =
               std::get_if<ParenthesizedExpression>(&res->tree->expression(cur).payload)) {
      cur = p->inner;
      ++paren_layers;
    }
    EXPECT_EQ(256U, paren_layers);
    EXPECT_TRUE(std::holds_alternative<IdentifierExpression>(res->tree->expression(cur).payload));
  }

  // 3. Malformed deep unclosed parens and row-value commas reject cleanly.
  {
    std::string unclosed = "SELECT ";
    unclosed.append(256U, '(');
    unclosed += "id";
    auto res = ParseOne(Utf8View{unclosed});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(ParseExpectation::RightParenthesis, res.error().expected);

    auto comma = ParseOne(Utf8View{"SELECT ((1, 2))"});
    ASSERT_FALSE(comma.has_value());
    EXPECT_EQ(ParseErrorCode::UnsupportedSyntax, comma.error().code);

    std::string too_deep = "SELECT ";
    too_deep.append(1200U, '(');
    too_deep += "id";
    too_deep.append(1200U, ')');
    auto depth_fail = ParseOne(Utf8View{too_deep});
    ASSERT_FALSE(depth_fail.has_value());
    EXPECT_EQ(ParseErrorCode::ParserDepthExceeded, depth_fail.error().code);
  }

  // 4. BinaryOperator::And only requests construction normalization when a potential false
  //    constant (0, 0x0, FALSE, IS/IS NOT, IN, subquery) precedes it.
  {
    const auto plain_and = ParseOne(Utf8View{"SELECT a FROM t WHERE a >= 2 AND b > 10"});
    ASSERT_TRUE(plain_and.has_value());
    ASSERT_TRUE(plain_and->tree.has_value());
    EXPECT_FALSE(plain_and->tree->needs_construction_normalization());

    for (const std::string_view sql : {
             "SELECT a FROM t WHERE a >= 2 AND 0",
             "SELECT a FROM t WHERE 0x0 AND a >= 2",
             "SELECT a FROM t WHERE a >= 2 AND FALSE",
             "SELECT a FROM t WHERE a >= 2 AND false",
             "SELECT a FROM t WHERE a IS NULL AND b > 10",
         }) {
      const auto norm = ParseOne(Utf8View{sql});
      ASSERT_TRUE(norm.has_value()) << sql;
      ASSERT_TRUE(norm->tree.has_value()) << sql;
      EXPECT_TRUE(norm->tree->needs_construction_normalization()) << sql;
    }
  }
}

}  // namespace
}  // namespace modern_sqlite
