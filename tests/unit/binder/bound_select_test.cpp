#include "modern_sqlite/binder/bound_select.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite {
namespace {

static_assert(!std::is_copy_constructible_v<BoundSelect>);
static_assert(!std::is_copy_assignable_v<BoundSelect>);
static_assert(std::is_nothrow_move_constructible_v<BoundSelect>);
static_assert(std::is_nothrow_move_assignable_v<BoundSelect>);
static_assert(!std::is_copy_constructible_v<BoundInsert>);
static_assert(!std::is_copy_assignable_v<BoundInsert>);
static_assert(std::is_nothrow_move_constructible_v<BoundInsert>);
static_assert(std::is_nothrow_move_assignable_v<BoundInsert>);
static_assert(!std::is_copy_constructible_v<BoundUpdate>);
static_assert(!std::is_copy_constructible_v<BoundDelete>);
static_assert(!std::is_copy_constructible_v<BoundCreateTable>);
static_assert(!std::is_copy_constructible_v<BoundCreateIndex>);
static_assert(!std::is_copy_constructible_v<BoundAnalyze>);
static_assert(!std::is_copy_constructible_v<BoundStatement>);
static_assert(std::is_nothrow_move_constructible_v<BoundStatement>);
static_assert(std::is_nothrow_move_assignable_v<BoundStatement>);

const BindEnvironment kStaticInitializationEnvironment = BindEnvironment::Core();

static_assert(!std::is_convertible_v<BoundSourceId, BoundSourceColumnId>);
static_assert(!std::is_convertible_v<BoundSourceColumnId, BoundSourceId>);
static_assert(!std::is_convertible_v<BoundQueryId, BoundSourceId>);
static_assert(!std::is_convertible_v<BoundQueryId, BoundExpressionId>);

TEST(Binder, SharesNativeCompoundDispatchAndBalancedSplitRules) {
  const std::array unions{CompoundOperator::Union, CompoundOperator::Union, CompoundOperator::Union,
                          CompoundOperator::Union};
  EXPECT_FALSE(BoundCompoundSplit({}, true).has_value());
  EXPECT_EQ(2U, BoundCompoundSplit(std::span{unions}.first(2), true));
  EXPECT_EQ(2U, BoundCompoundSplit(std::span{unions}.first(3), true));
  EXPECT_EQ(2U, BoundCompoundSplit(unions, true));
  EXPECT_EQ(4U, BoundCompoundSplit(unions, false));
  const std::array mixed{CompoundOperator::Except, CompoundOperator::Union, CompoundOperator::Union,
                         CompoundOperator::Union};
  EXPECT_EQ(3U, BoundCompoundSplit(mixed, true));
  const std::array excepts{CompoundOperator::Except, CompoundOperator::Except,
                           CompoundOperator::Except};
  EXPECT_EQ(3U, BoundCompoundSplit(excepts, true));
  EXPECT_FALSE(BoundCompoundRequiresMerge(CompoundOperator::UnionAll, false, false));
  EXPECT_FALSE(BoundCompoundRequiresMerge(CompoundOperator::Union, false, true));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Union, true, true));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Union, false, false));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Except, false, true));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Intersect, false, true));
}

[[nodiscard]] SourceSpan Span(std::size_t begin, std::size_t end) {
  const auto span = SourceSpan::FromBounds(ByteOffset{begin}, ByteOffset{end});
  if (!span.has_value()) {
    throw std::logic_error{"invalid binder test source span"};
  }
  return *span;
}

[[nodiscard]] SyntaxTree ParseTree(std::string_view sql) {
  ParseResult parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value()) {
    throw std::runtime_error{std::string{ParseErrorMessage(parsed.error())}};
  }
  if (!parsed->tree.has_value()) {
    throw std::runtime_error{"binder test SQL did not produce a statement"};
  }
  return std::move(*parsed->tree);
}

[[nodiscard]] CatalogIndexTerm ColumnTerm(std::size_t column, std::string collation = "BINARY") {
  return CatalogIndexTerm{
      .target = ColumnId{column},
      .collation_name = std::move(collation),
      .order = SortOrder::Ascending,
  };
}

[[nodiscard]] CatalogSnapshotPtr TestCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 17, .generation = 9},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items("
                "id INTEGER PRIMARY KEY, "
                "Name TEXT COLLATE NOCASE, "
                "Score REAL, "
                "rowid TEXT, "
                "TRUE INTEGER"
                ")"));
  input.definitions.push_back(
      ParseTree("CREATE TABLE CustomCollation(Value TEXT COLLATE missing)"));
  input.definitions.push_back(ParseTree("CREATE TABLE wr(key TEXT PRIMARY KEY) WITHOUT ROWID"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "Name",
                  .declared_type = "TEXT",
                  .collation_name = "NOCASE",
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
              CatalogColumnInput{
                  .name = "rowid",
                  .declared_type = "TEXT",
              },
              CatalogColumnInput{
                  .name = "TRUE",
                  .declared_type = "INTEGER",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{1},
      .name = "CustomCollation",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
                  .collation_name = "missing",
              },
          },
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{2},
      .name = "wr",
      .root_page = RootPageId{4},
      .columns =
          {
              CatalogColumnInput{
                  .name = "key",
                  .declared_type = "TEXT",
                  .primary_key = true,
              },
          },
      .without_rowid = true,
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{2},
      .name = "sqlite_autoindex_wr_1",
      .table = TableId{2},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::PrimaryKey,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(0),
          },
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] CatalogSnapshotPtr CollatedRowIdCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 19, .generation = 10},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE Items(id INTEGER PRIMARY KEY COLLATE NOCASE)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .collation_name = "NOCASE",
                  .primary_key = true,
              },
          },
      .rowid_alias = ColumnId{0},
  });
  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] ExpressionId ColumnDefaultExpression(const SyntaxTree& tree,
                                                   std::size_t column_index) {
  const auto& table = std::get<CreateTableStatement>(tree.statement());
  for (const ColumnConstraint& constraint : table.columns.at(column_index).constraints) {
    if (const auto* default_value = std::get_if<DefaultColumnConstraint>(&constraint.payload);
        default_value != nullptr) {
      return default_value->expression;
    }
  }
  throw std::runtime_error{"test column has no default expression"};
}

[[nodiscard]] std::string_view CreateDefaultText(const BoundCreateTable& table, ColumnId column) {
  const auto expression = table.columns()[column.value].default_expression;
  if (!expression.has_value()) {
    throw std::runtime_error{"bound test column has no default expression"};
  }
  const auto text = Slice(table.source(), *expression);
  if (!text.has_value()) {
    throw std::runtime_error{"bound test default is outside its source"};
  }
  return text->bytes();
}

[[nodiscard]] CatalogSnapshotPtr DefaultOwnerCatalog(
    SyntaxTree definition, std::vector<std::shared_ptr<const SqlValue>> extracted_values) {
  const auto& columns = std::get<CreateTableStatement>(definition.statement()).columns;
  if (columns.size() != extracted_values.size()) {
    throw std::runtime_error{"default-owner fixture column count differs"};
  }
  CatalogTableInput table{
      .definition = SchemaDefinitionId{0},
      .name = "DefaultOwner",
      .root_page = RootPageId{2},
  };
  for (std::size_t index = 0; index < columns.size(); ++index) {
    const auto name = Slice(definition.source(), columns[index].name);
    if (!name.has_value()) {
      throw std::runtime_error{"default-owner fixture name is invalid"};
    }
    std::optional<std::string> declared_type;
    const auto& type_name = columns[index].type_name;
    if (type_name.has_value()) {
      const auto type = Slice(definition.source(), *type_name);
      if (!type.has_value()) {
        throw std::runtime_error{"default-owner fixture type is invalid"};
      }
      declared_type = type->bytes();
    }
    table.columns.push_back(CatalogColumnInput{
        .name = std::string{name->bytes()},
        .declared_type = std::move(declared_type),
        .default_expression =
            SchemaExpression{.definition = SchemaDefinitionId{0},
                             .expression = ColumnDefaultExpression(definition, index)},
        .missing_record_value = std::move(extracted_values[index]),
    });
  }
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 23, .generation = 11},
  };
  input.definitions.push_back(std::move(definition));
  input.tables.push_back(std::move(table));
  auto created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return std::move(*created);
}

[[nodiscard]] CatalogSnapshotPtr MutationCatalog() {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 23, .generation = 11},
  };

  SyntaxTree items = ParseTree(
      "CREATE TABLE Items("
      "id INTEGER PRIMARY KEY, "
      "Name TEXT NOT NULL DEFAULT 'seed', "
      "Score REAL"
      ")");
  const ExpressionId name_default = ColumnDefaultExpression(items, 1);
  input.definitions.push_back(std::move(items));
  input.definitions.push_back(
      ParseTree("CREATE TABLE IndexedItems(id INTEGER PRIMARY KEY, Value TEXT)"));
  input.definitions.push_back(ParseTree("CREATE TABLE wr(key TEXT PRIMARY KEY) WITHOUT ROWID"));
  input.definitions.push_back(ParseTree("CREATE INDEX idx_items_value ON IndexedItems(Value)"));
  input.definitions.push_back(ParseTree("CREATE TABLE Shadowed(rowid TEXT, Value TEXT)"));
  SyntaxTree dynamic_default =
      ParseTree("CREATE TABLE DynamicDefault(Value TEXT DEFAULT CURRENT_DATE)");
  const ExpressionId dynamic_default_expression = ColumnDefaultExpression(dynamic_default, 0);
  input.definitions.push_back(std::move(dynamic_default));

  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "Items",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "Name",
                  .declared_type = "TEXT",
                  .not_null_conflict = ConflictAction::Default,
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{0},
                          .expression = name_default,
                      },
                  .missing_record_value = std::make_shared<const SqlValue>(SqlValue::Text("seed")),
              },
              CatalogColumnInput{
                  .name = "Score",
                  .declared_type = "REAL",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{1},
      .name = "IndexedItems",
      .root_page = RootPageId{3},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
              },
          },
      .rowid_alias = ColumnId{0},
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{2},
      .name = "wr",
      .root_page = RootPageId{4},
      .columns =
          {
              CatalogColumnInput{
                  .name = "key",
                  .declared_type = "TEXT",
                  .primary_key = true,
              },
          },
      .without_rowid = true,
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{4},
      .name = "Shadowed",
      .root_page = RootPageId{6},
      .columns =
          {
              CatalogColumnInput{
                  .name = "rowid",
                  .declared_type = "TEXT",
              },
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
              },
          },
  });
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{5},
      .name = "DynamicDefault",
      .root_page = RootPageId{7},
      .columns =
          {
              CatalogColumnInput{
                  .name = "Value",
                  .declared_type = "TEXT",
                  .default_expression =
                      SchemaExpression{
                          .definition = SchemaDefinitionId{5},
                          .expression = dynamic_default_expression,
                      },
              },
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{3},
      .name = "idx_items_value",
      .table = TableId{1},
      .root_page = RootPageId{5},
      .origin = IndexOrigin::CreateIndex,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(1),
              CatalogIndexTerm{
                  .target = RowIdIndexTerm{},
                  .collation_name = "BINARY",
                  .order = SortOrder::Ascending,
              },
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{2},
      .name = "sqlite_autoindex_wr_1",
      .table = TableId{2},
      .root_page = RootPageId{4},
      .origin = IndexOrigin::PrimaryKey,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              ColumnTerm(0),
          },
  });

  CatalogSnapshotResult created = CatalogSnapshot::Create(std::move(input));
  if (!created.has_value()) {
    throw std::runtime_error{created.error().detail};
  }
  return *std::move(created);
}

[[nodiscard]] BoundSelect BindOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                      BindEnvironment environment = BindEnvironment::Core(),
                                      BindOptions options = {}) {
  BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, environment, options);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  return std::move(*bound);
}

TEST(Binder, PreservesNativeInFormsAndSemanticConstnessWithoutChoosingMaterialization) {
  const auto bound =
      BindOrThrow("SELECT 1 IN (1),1 IN (?1),1 IN (\"1\"),id IN (1,2,3),id IN (id,2,3) FROM Items",
                  TestCatalog());
  ASSERT_EQ(5U, bound.result_columns().size());
  for (std::size_t index = 0; index < 2U; ++index) {
    const auto& comparison = std::get<BoundComparisonExpression>(
        bound.expression(bound.result_columns()[index].expression).payload);
    EXPECT_EQ(SqlComparison::Equal, comparison.comparison);
    EXPECT_TRUE(
        std::holds_alternative<BoundUnaryExpression>(bound.expression(comparison.right).payload));
  }
  const auto& quoted =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[2].expression).payload);
  EXPECT_EQ(1U, quoted.values.size());
  EXPECT_TRUE(quoted.rhs_is_constant);
  const auto& constant =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[3].expression).payload);
  EXPECT_TRUE(constant.rhs_is_constant);
  EXPECT_EQ(TypeAffinity::Integer, constant.affinity);
  const auto& varying =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[4].expression).payload);
  EXPECT_FALSE(varying.rhs_is_constant);
  EXPECT_EQ("in", BoundExpressionKindName(BoundExpressionKind::In));
}

TEST(Binder, RetainsPartialInBooleanRewritesAndDiscardedAggregateIdentity) {
  const auto bound = BindOrThrow(
      "SELECT TRUE,TRUE IN (TRUE),1 IN (TRUE+id),1 IN (id+TRUE) FROM Items", TestCatalog());
  EXPECT_TRUE(std::holds_alternative<BoundColumnExpression>(
      bound.expression(bound.result_columns()[0].expression).payload));
  const auto& rewritten = std::get<BoundComparisonExpression>(
      bound.expression(bound.result_columns()[1].expression).payload);
  const auto& positive = std::get<BoundUnaryExpression>(bound.expression(rewritten.right).payload);
  EXPECT_TRUE(
      std::get<BoundLiteralExpression>(bound.expression(positive.operand).payload).boolean_keyword);
  const auto& prefix =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[2].expression).payload);
  const auto& prefix_sum =
      std::get<BoundBinaryExpression>(bound.expression(prefix.values.front()).payload);
  EXPECT_TRUE(
      std::holds_alternative<BoundLiteralExpression>(bound.expression(prefix_sum.left).payload));
  const auto& suffix =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[3].expression).payload);
  const auto& suffix_sum =
      std::get<BoundBinaryExpression>(bound.expression(suffix.values.front()).payload);
  EXPECT_TRUE(
      std::holds_alternative<BoundColumnExpression>(bound.expression(suffix_sum.right).payload));
  const auto aggregate = BindOrThrow("SELECT sum(id) IN () FROM Items", TestCatalog());
  const auto& empty = aggregate.expression(aggregate.result_columns().front().expression);
  EXPECT_TRUE(empty.properties.contains_aggregate);
  EXPECT_TRUE(std::holds_alternative<BoundBinaryExpression>(empty.payload));
}

TEST(Binder, ClassifiesInAfterNativeZeroIntegerConstruction) {
  const auto bound = BindOrThrow(
      "SELECT id IN (1,0 AND absent_column,3),id IN (1,id AND 0x0,3),"
      "id IN (1,0_0 AND id,3),id IN (1,+0 AND id,3),"
      "id IN (1,0 COLLATE BINARY AND id,3) FROM Items",
      TestCatalog());
  ASSERT_EQ(5U, bound.result_columns().size());
  for (std::size_t index = 0; index < bound.result_columns().size(); ++index) {
    const auto& membership = std::get<BoundInExpression>(
        bound.expression(bound.result_columns()[index].expression).payload);
    EXPECT_EQ(index < 2U, membership.rhs_is_constant);
    if (index < 2U) {
      const auto& zero =
          std::get<BoundLiteralExpression>(bound.expression(membership.values[1]).payload);
      EXPECT_EQ(0, zero.value.integer_value());
      EXPECT_FALSE(zero.boolean_keyword);
    }
  }
}

TEST(Binder, KeepsElidedInParameterSlotsAndCorrelatedMembershipOwners) {
  const auto parameters = BindOrThrow("SELECT ?9 IN (),? IN (1)", TestCatalog());
  EXPECT_EQ(10U, parameters.parameters().size());
  EXPECT_EQ(0, std::get<BoundLiteralExpression>(
                   parameters.expression(parameters.result_columns().front().expression).payload)
                   .value.integer_value());
  const auto correlated = BindOrThrow("SELECT (SELECT id IN (1,2,3)) FROM Items", TestCatalog());
  EXPECT_EQ(2U, correlated.query_count());
  EXPECT_EQ(1U, correlated.query(BoundQueryId{1}).captures.size());
}

[[nodiscard]] BoundStatement BindStatementOrThrow(
    std::string_view sql, const CatalogSnapshotPtr& catalog,
    BindEnvironment environment = BindEnvironment::Core(), BindOptions options = {}) {
  BindStatementResult bound = BindStatement(ParseTree(sql), catalog, environment, options);
  if (!bound.has_value()) {
    throw std::runtime_error{bound.error().detail};
  }
  return std::move(*bound);
}

void ExpectStatementBindError(std::string_view sql, const CatalogSnapshotPtr& catalog,
                              BindErrorCode code, ErrorCode base_code,
                              std::string_view detail_fragment) {
  const BindStatementResult bound = BindStatement(ParseTree(sql), catalog);
  ASSERT_FALSE(bound.has_value()) << sql;
  EXPECT_EQ(code, bound.error().code) << sql;
  EXPECT_EQ(base_code, bound.error().base_error_code()) << sql;
  EXPECT_NE(std::string_view::npos, bound.error().detail.find(detail_fragment)) << sql;
}

void ExpectBindError(std::string_view sql, const CatalogSnapshotPtr& catalog, BindErrorCode code,
                     std::string_view detail, BindEnvironment environment = BindEnvironment::Core(),
                     BindOptions options = {}) {
  const BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog, environment, options);
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(code, bound.error().code);
  EXPECT_EQ(detail, bound.error().detail);
}

void ExpectPreparationError(std::string_view sql, const CatalogSnapshotPtr& catalog,
                            BindErrorCode code, std::string_view detail, bool schema_check,
                            BindOptions options = {}) {
  SCOPED_TRACE(sql);
  const auto check = [&](const auto& bound) {
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(code, bound.error().code);
    EXPECT_EQ(detail, bound.error().detail);
    EXPECT_EQ(schema_check, bound.error().requires_schema_check);
  };
  check(BindSelectStatement(ParseTree(sql), catalog, BindEnvironment::Core(), options));
  check(BindStatement(ParseTree(sql), catalog, BindEnvironment::Core(), options));
}

[[nodiscard]] const BoundExpression& ResultExpression(const BoundSelect& select,
                                                      std::size_t index) {
  return select.expression(select.result_columns()[index].expression);
}

template <typename T>
[[nodiscard]] T RequiredOptional(std::optional<T> value) {
  if (!value.has_value()) {
    throw std::runtime_error{"binder test expected an optional value"};
  }
  return std::move(*value);
}

template <typename Tag>
[[nodiscard]] BoundId<Tag> RequiredOptional(CompactOptionalBoundId<Tag> value) {
  if (!value.has_value()) {
    throw std::runtime_error{"binder test expected an optional value"};
  }
  return *value;
}

[[nodiscard]] std::string_view CollationName(const BoundSelect& select, BoundCollationId id) {
  return select.collations()[id.value()].name;
}

[[nodiscard]] std::string_view FunctionName(const BoundSelect& select, BoundFunctionId id) {
  return select.functions()[id.value()].name;
}

[[nodiscard]] Result<SqlValue> StubScalar(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue{};
}

TEST(Binder, NormalizesNativeConstructorsWithoutMembershipContext) {
  const auto catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    std::int64_t value;
  };
  for (const auto& test : {
           Case{"SELECT missing_name AND 0", 0},
           Case{"SELECT 0 AND (missing_name+1)", 0},
           Case{"SELECT missing_name AND 0x0", 0},
           Case{"SELECT 0 AND (SELECT missing_name)", 0},
           Case{"SELECT 0 AND (SELECT missing_function(1))", 0},
           Case{"SELECT 0 AND (SELECT 1,2)", 0},
           Case{"SELECT 0 AND (SELECT 1 UNION ALL SELECT 1,2)", 0},
           Case{"SELECT 0x10000000000000000 IS NULL", 0},
           Case{"SELECT +0x10000000000000000 IS NULL", 0},
           Case{"SELECT 0x10000000000000000 IS NOT NULL", 1},
           Case{"SELECT x'CAFE' IS NOT NULL", 1},
           Case{"SELECT 'it''s' IS NULL", 0},
       }) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    ASSERT_EQ(1U, bound.result_columns().size());
    EXPECT_EQ(1U, bound.query_count());
    const auto* literal = std::get_if<BoundLiteralExpression>(&ResultExpression(bound, 0).payload);
    ASSERT_NE(nullptr, literal);
    EXPECT_EQ(test.value, literal->value.integer_value());
    EXPECT_FALSE(literal->boolean_keyword);
  }
}

TEST(Binder, PreservesNativeConstructionFlagAndWrapperBoundaries) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT -0 AND missing_name",
           "SELECT +0 AND missing_name",
           "SELECT 0_0 AND missing_name",
           "SELECT FALSE AND missing_name",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchColumn, "no such column: missing_name");
  }
  ExpectBindError("SELECT 0 AND missing_function(1)", catalog, BindErrorCode::NoSuchFunction,
                  "no such function: missing_function");
  for (const std::string_view sql : {
           "SELECT (0x10000000000000000 COLLATE BINARY) IS NULL",
           "SELECT likely(0x10000000000000000) IS NULL",
       }) {
    SCOPED_TRACE(sql);
    const auto bound = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(BindErrorCode::InvalidLiteral, bound.error().code);
  }
}

TEST(Binder, RetainsParameterMetadataAcrossOrdinaryConstructionDeletion) {
  const auto catalog = TestCatalog();
  auto bound = BindOrThrow("SELECT missing_name AND 0,0 AND ?9,?1 AND 0", catalog);
  EXPECT_EQ(9U, bound.parameters().size());
  EXPECT_EQ("?1", bound.parameters()[0].name);
  EXPECT_EQ("?9", bound.parameters()[8].name);
  for (const auto& result : bound.result_columns()) {
    const auto& literal =
        std::get<BoundLiteralExpression>(bound.expression(result.expression).payload);
    EXPECT_EQ(0, literal.value.integer_value());
    EXPECT_FALSE(literal.boolean_keyword);
  }
  BoundSelect moved = std::move(bound);
  EXPECT_EQ(9U, moved.parameters().size());
  EXPECT_EQ("SELECT missing_name AND 0,0 AND ?9,?1 AND 0", moved.source().bytes());
  const auto rejected = BindSelectStatement(ParseTree("SELECT 0 AND ?32767"), catalog);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(BindErrorCode::InvalidVariableNumber, rejected.error().code);
}

TEST(Binder, RejectsMalformedLiteralKindsBeforeConstructorDeletion) {
  const SourceSpan full = Span(0, 14);
  const SourceSpan result = Span(7, 14);
  std::vector<Expression> expressions{
      Expression{.span = Span(7, 8),
                 .payload = LiteralExpression{.kind = LiteralKind::Real, .token = Span(7, 8)}},
      Expression{.span = Span(13, 14),
                 .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = Span(13, 14)}},
      Expression{.span = result,
                 .payload = BinaryExpression{.op = BinaryOperator::And,
                                             .operator_span = Span(9, 12),
                                             .left = ExpressionId{0},
                                             .right = ExpressionId{1}}},
  };
  Statement statement = SelectStatement{
      .span = full,
      .first = SelectCore{.span = full,
                          .result_columns = {ResultColumn{.span = result,
                                                          .expression = ExpressionId{2}}}},
  };
  auto tree = SyntaxTree::Create("SELECT 1 AND 0", std::move(expressions), std::move(statement));
  ASSERT_TRUE(tree.has_value());
  const auto bound = BindSelectStatement(std::move(*tree), TestCatalog());
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(BindErrorCode::InternalInvariant, bound.error().code);
}

TEST(Binder, PreservesDoubleQuotedLiteralNameResolutionDuringConstruction) {
  const auto literal_tree = [](std::string_view sql) {
    auto parsed = ParseTree(sql);
    std::vector<Expression> expressions(parsed.expressions().begin(), parsed.expressions().end());
    for (auto& expression : expressions) {
      const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      if (identifier == nullptr || identifier->name.parts.size() != 1U) {
        continue;
      }
      const SourceSpan token = identifier->name.parts.front();
      if (!parsed.source()
               .bytes()
               .substr(token.begin().value(), token.length().value())
               .starts_with('"')) {
        continue;
      }
      expression.payload = LiteralExpression{.kind = LiteralKind::String, .token = token};
    }
    Statement statement = parsed.statement();
    auto tree = SyntaxTree::Create(std::string{parsed.source().bytes()}, std::move(expressions),
                                   std::move(statement));
    if (!tree.has_value()) {
      throw std::runtime_error{tree.error().ToString()};
    }
    return std::move(*tree);
  };
  const auto catalog = TestCatalog();
  auto column = BindSelectStatement(literal_tree("SELECT \"Name\" IS NULL FROM Items"), catalog);
  ASSERT_TRUE(column.has_value());
  const auto* comparison =
      std::get_if<BoundComparisonExpression>(&ResultExpression(*column, 0).payload);
  ASSERT_NE(nullptr, comparison);
  EXPECT_TRUE(
      std::holds_alternative<BoundColumnExpression>(column->expression(comparison->left).payload));
  auto rejected = BindSelectStatement(literal_tree("SELECT \"missing\" IS NULL"), catalog,
                                      BindEnvironment::Core(),
                                      BindOptions{.enable_double_quoted_strings = false});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchColumn, rejected.error().code);
  auto fallback = BindSelectStatement(literal_tree("SELECT \"missing\" IS NULL"), catalog);
  ASSERT_TRUE(fallback.has_value());
  const auto* fallback_comparison =
      std::get_if<BoundComparisonExpression>(&ResultExpression(*fallback, 0).payload);
  ASSERT_NE(nullptr, fallback_comparison);
  const auto& text =
      std::get<BoundLiteralExpression>(fallback->expression(fallback_comparison->left).payload);
  EXPECT_EQ("missing", RequiredOptional(text.value.text_value()).bytes());
}

TEST(StatementBinder, PreservesBareDefaultNamesDuringConstructionValidation) {
  const auto catalog = MutationCatalog();
  const auto ordinary = BindStatementOrThrow(
      "CREATE TABLE DefaultNames(a TEXT DEFAULT word,b INTEGER DEFAULT 1)", catalog);
  const auto& create = std::get<BoundCreateTable>(ordinary);
  EXPECT_EQ("word", CreateDefaultText(create, ColumnId{0}));
  const auto with_expr_default = BindStatement(
      ParseTree("CREATE TABLE DefaultNames(a TEXT DEFAULT word,b INTEGER DEFAULT (1 IS NULL))"),
      catalog);
  ASSERT_TRUE(with_expr_default.has_value());
}

TEST(Binder, RejectsValueEquivalentNonliteralIntegerOneHints) {
  for (const std::string_view expression :
       {"TRUE", "+TRUE", "likely(1)", "1 COLLATE BINARY", "-0xffffffffffffffff"}) {
    SCOPED_TRACE(expression);
    auto bound =
        BindSelectStatement(ParseTree("SELECT 1 LIMIT " + std::string{expression}), TestCatalog());
    ASSERT_TRUE(bound.has_value());
    ASSERT_NE(nullptr, bound->limit());
    EXPECT_FALSE(BoundExpressionIsIntegerOne(bound->expressions(), bound->limit()->limit));
  }
}

TEST(Binder, RecognizesOnlyNativeSignedIntegerLiteralValues) {
  struct Case {
    std::string_view expression;
    std::optional<std::int32_t> value;
  };
  for (const Case& test : {
           Case{"0", 0},
           Case{"+1", 1},
           Case{"-(+2)", -2},
           Case{"-(-2)", 2},
           Case{"2147483647", std::numeric_limits<std::int32_t>::max()},
           Case{"-2147483647", -std::numeric_limits<std::int32_t>::max()},
           Case{"2147483648", std::nullopt},
           Case{"-2147483648", std::nullopt},
           Case{"1.0", std::nullopt},
           Case{"TRUE", std::nullopt},
           Case{"likely(2)", std::nullopt},
           Case{"2 COLLATE BINARY", std::nullopt},
           Case{"-0xffffffffffffffff", std::nullopt},
       }) {
    SCOPED_TRACE(test.expression);
    auto bound = BindSelectStatement(ParseTree("SELECT 1 LIMIT " + std::string{test.expression}),
                                     TestCatalog());
    ASSERT_TRUE(bound.has_value());
    ASSERT_NE(nullptr, bound->limit());
    EXPECT_EQ(test.value,
              BoundExpressionIntegerLiteralValue(bound->expressions(), bound->limit()->limit));
    EXPECT_FALSE(
        BoundExpressionIntegerLiteralValue(
            bound->expressions(), BoundExpressionId{std::numeric_limits<std::uint32_t>::max()})
            .has_value());
  }
}

TEST(BinderApi, ExposesStableKindsErrorsAndOwnership) {
  EXPECT_EQ("literal", BoundExpressionKindName(BoundExpressionKind::Literal));
  EXPECT_EQ("truth_test", BoundExpressionKindName(BoundExpressionKind::TruthTest));
  EXPECT_EQ("aggregate_call", BoundExpressionKindName(BoundExpressionKind::AggregateCall));
  EXPECT_EQ("literal_token", BoundExpressionKindName(BoundExpressionKind::LiteralToken));
  EXPECT_EQ(BoundExpressionKind::Column,
            BoundExpressionKindOf(BoundExpression{
                .payload = BoundColumnExpression{.column = BoundSourceColumnId{0}}}));
  EXPECT_EQ(BoundExpressionKind::LiteralToken,
            BoundExpressionKindOf(
                BoundExpression{.payload = BoundLiteralTokenExpression{.token = Utf8View{"1"}}}));
  EXPECT_EQ("unknown",
            BoundExpressionKindName(static_cast<BoundExpressionKind>(255)));  // NOLINT

  EXPECT_EQ("no_such_table", BindErrorCodeName(BindErrorCode::NoSuchTable));
  EXPECT_EQ("invalid_variable_number", BindErrorCodeName(BindErrorCode::InvalidVariableNumber));
  EXPECT_EQ("indexed_table_unsupported", BindErrorCodeName(BindErrorCode::IndexedTableUnsupported));
  EXPECT_EQ("order_by_term_out_of_range", BindErrorCodeName(BindErrorCode::OrderByTermOutOfRange));
  EXPECT_EQ("group_by_term_out_of_range", BindErrorCodeName(BindErrorCode::GroupByTermOutOfRange));
  EXPECT_EQ("aggregate_misuse", BindErrorCodeName(BindErrorCode::AggregateMisuse));
  EXPECT_EQ("having_without_aggregate", BindErrorCodeName(BindErrorCode::HavingWithoutAggregate));
  EXPECT_EQ("aggregate_term_limit_exceeded",
            BindErrorCodeName(BindErrorCode::AggregateTermLimitExceeded));
  EXPECT_EQ("compound_order_by_term", BindErrorCodeName(BindErrorCode::CompoundOrderByTerm));
  EXPECT_EQ("compound_column_count", BindErrorCodeName(BindErrorCode::CompoundColumnCount));
  EXPECT_EQ("values_column_count", BindErrorCodeName(BindErrorCode::ValuesColumnCount));
  EXPECT_EQ("index_already_exists", BindErrorCodeName(BindErrorCode::IndexAlreadyExists));
  EXPECT_EQ("unknown", BindErrorCodeName(static_cast<BindErrorCode>(255)));  // NOLINT

  EXPECT_EQ(ErrorCode::Generic, BindError{.code = BindErrorCode::NoSuchColumn}.base_error_code());
  EXPECT_EQ(ErrorCode::TooLarge,
            BindError{.code = BindErrorCode::ResultColumnLimitExceeded}.base_error_code());
  EXPECT_EQ(ErrorCode::TooLarge,
            BindError{.code = BindErrorCode::AggregateTermLimitExceeded}.base_error_code());
  EXPECT_EQ(ErrorCode::Protocol,
            BindError{.code = BindErrorCode::IndexedTableUnsupported}.base_error_code());
  EXPECT_EQ(ErrorCode::Misuse, BindError{.code = BindErrorCode::InvalidInput}.base_error_code());
  EXPECT_EQ(0U, BindEnvironment::Core().registration_generation());
}

TEST(Binder, PublishesSchemaChecksFromResolverProvenanceRatherThanFinalErrorShape) {
  struct Case {
    std::string_view sql;
    bool schema_check;
  };
  const std::array cases{
      Case{.sql = "SELECT id FROM absent_table", .schema_check = true},
      Case{.sql = "SELECT absent_column FROM Items", .schema_check = true},
      Case{.sql = "SELECT id FROM Items a,Items b", .schema_check = true},
      Case{.sql = "SELECT id FROM Items UNION ALL SELECT id FROM Items ORDER BY absent_column",
           .schema_check = true},
      Case{.sql = "VALUES(1),(2) UNION ALL SELECT Name FROM Items ORDER BY Score",
           .schema_check = true},
      Case{.sql = "VALUES(1),(2) UNION ALL SELECT Name FROM Items ORDER BY Score+1",
           .schema_check = true},
      Case{.sql = "VALUES(1),(2) UNION ALL SELECT id FROM Items ORDER BY abs(7)",
           .schema_check = false},
      Case{.sql = R"(VALUES(1),(2) UNION ALL SELECT Name FROM Items ORDER BY "absent_column")",
           .schema_check = false},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY x+1", .schema_check = false},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY abs(x)", .schema_check = false},
      Case{.sql = "SELECT (SELECT id) AS x FROM Items "
                  "UNION ALL SELECT (SELECT id) AS x FROM Items ORDER BY x+1",
           .schema_check = false},
      Case{.sql = "SELECT EXISTS(SELECT (SELECT o.id) AS x "
                  "UNION ALL SELECT (SELECT o.id) AS x ORDER BY x+1) FROM Items o",
           .schema_check = false},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1", .schema_check = true},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3", .schema_check = false},
      Case{.sql = "SELECT EXISTS(SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3)",
           .schema_check = false},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY missing,3", .schema_check = true},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY absent_function(),3",
           .schema_check = false},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY 3,missing", .schema_check = false},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY 1 COLLATE missing_collation,missing",
           .schema_check = true},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY missing,1 COLLATE missing_collation",
           .schema_check = true},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY 0 AND missing,missing_later",
           .schema_check = false},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY missing_first,0 AND missing",
           .schema_check = true},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY 1 IS NOT NULL,missing_later",
           .schema_check = true},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY 7 NOT IN (),missing_later",
           .schema_check = true},
      Case{.sql = "VALUES(7),(8) UNION ALL SELECT 9 AS column1 ORDER BY column1+0",
           .schema_check = false},
      Case{.sql = "VALUES(7),(8) UNION ALL SELECT 9 AS column1 ORDER BY abs(column1)",
           .schema_check = false},
      Case{.sql = "VALUES(7),(8) UNION ALL SELECT 9 "
                  "ORDER BY \"2-ROW VALUES CLAUSE\".column1+0,3",
           .schema_check = false},
      Case{.sql = "SELECT absent_alias.* FROM Items", .schema_check = false},
      Case{.sql = "SELECT absent_function(id) FROM Items", .schema_check = false},
      Case{.sql = "SELECT id FROM Items UNION ALL SELECT id FROM Items ORDER BY 99",
           .schema_check = false},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindSelectStatement(ParseTree(test.sql), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(test.schema_check, bound.error().requires_schema_check);
    const auto statement = BindStatement(ParseTree(test.sql), catalog);
    ASSERT_FALSE(statement.has_value());
    EXPECT_EQ(test.schema_check, statement.error().requires_schema_check);
  }
}

TEST(Binder, PublishesWritableSchemaChecksFromNativeFailureOrigins) {
  struct Case {
    std::string_view sql;
    bool schema_check;
  };
  const std::array cases{
      Case{.sql = "INSERT INTO absent_table VALUES(1)", .schema_check = true},
      Case{.sql = "INSERT INTO Items(absent_column) VALUES(1)", .schema_check = true},
      Case{.sql = "UPDATE absent_table SET id=1", .schema_check = true},
      Case{.sql = "UPDATE Items SET absent_column=1", .schema_check = true},
      Case{.sql = "DELETE FROM absent_table", .schema_check = true},
      Case{.sql = "CREATE TABLE Items(x)", .schema_check = true},
      Case{.sql = "CREATE TABLE sqlite_reserved(x)", .schema_check = true},
      Case{.sql = "CREATE INDEX candidate ON absent_table(x)", .schema_check = true},
      Case{.sql = "CREATE INDEX candidate ON Items(absent_column)", .schema_check = true},
      Case{.sql = "ANALYZE absent_table", .schema_check = true},
      Case{.sql = "CREATE TABLE duplicate_columns(x,x)", .schema_check = false},
      Case{.sql = "CREATE INDEX Items ON Items(id)", .schema_check = false},
      Case{.sql = "INSERT INTO Items(id) VALUES(absent_function())", .schema_check = false},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindStatement(ParseTree(test.sql), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(test.schema_check, bound.error().requires_schema_check);
  }
}

TEST(Binder, PreservesSchemaChecksThroughFailedCompoundOrderingCandidates) {
  const auto bound = BindSelectStatement(
      ParseTree("SELECT * FROM Items UNION ALL SELECT * FROM Items ORDER BY absent_column"),
      TestCatalog());
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(BindErrorCode::CompoundOrderByTerm, bound.error().code);
  EXPECT_TRUE(bound.error().requires_schema_check);
  const auto next =
      BindSelectStatement(ParseTree("SELECT absent_alias.* FROM Items"), TestCatalog());
  ASSERT_FALSE(next.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchTable, next.error().code);
  EXPECT_FALSE(next.error().requires_schema_check);
}

TEST(Binder, PublishesOneCanonicalRootQueryMetadataOwner) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT id FROM Items ORDER BY id LIMIT ?1",
           "VALUES(1),(2) UNION ALL SELECT id FROM Items ORDER BY 1 LIMIT ?1 OFFSET ?2",
           "SELECT count() FROM Items a FULL JOIN Items b USING(id)",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    const BoundQuery& query = bound.root_query();
    EXPECT_EQ(BoundQueryId{0}, query.id);
    EXPECT_FALSE(query.parent.has_value());
    EXPECT_TRUE(query.captures.empty());
    EXPECT_EQ(0U, query.core_begin);
    EXPECT_EQ(bound.query_cores().size(), query.core_count);
    EXPECT_EQ(bound.compound_operators().data(), query.compound_operators.data());
    EXPECT_EQ(bound.compound_collations().data(), query.compound_collations.data());
    EXPECT_EQ(bound.result_columns().data(), query.output_columns.data());
    EXPECT_EQ(bound.order_by().data(), query.order_by.data());
    EXPECT_EQ(bound.limit(), query.limit.has_value() ? &*query.limit : nullptr);
  }
}

TEST(Binder, PublishesRegisteredCollationsForSourceFreeSymbolDemand) {
  const auto environment = BindEnvironment::Core();
  const auto bound = BindOrThrow("SELECT 'A' COLLATE NOCASE='a'", TestCatalog(), environment);
  ASSERT_FALSE(bound.collations().empty());
  const auto registered = bound.registered_collations();
  ASSERT_EQ(environment.collations().size(), registered.size());
  for (std::size_t index = 0; index < registered.size(); ++index) {
    EXPECT_EQ(environment.collations()[index]->name(), registered[index]);
  }
}

TEST(Binder, PublishesRegisteredCollationsForUnindexedJoinedScopes) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql :
       {"SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name",
        "SELECT (SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name LIMIT 1)"}) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    const std::span<const std::string> registered = bound.registered_collations();
    ASSERT_EQ(3U, registered.size());
    EXPECT_EQ("BINARY", registered[0]);
    EXPECT_EQ("NOCASE", registered[1]);
    EXPECT_EQ("RTRIM", registered[2]);
  }
  const BoundSelect single = BindOrThrow("SELECT Name FROM Items", catalog);
  const auto environment = BindEnvironment::Core();
  const auto registered = single.registered_collations();
  ASSERT_EQ(environment.collations().size(), registered.size());
  for (std::size_t index = 0; index < registered.size(); ++index) {
    EXPECT_EQ(environment.collations()[index]->name(), registered[index]);
  }
  const auto no_symbol = BindOrThrow("SELECT 1", catalog);
  EXPECT_TRUE(no_symbol.collations().empty());
  EXPECT_TRUE(no_symbol.registered_collations().empty());
}

TEST(Binder, RetainsRegisteredNamesWithoutRequiringUnusedCollations) {
  const auto catalog = TestCatalog();
  const auto environment = BindEnvironment::Core();
  for (const std::string_view sql :
       {"SELECT 1 COLLATE missing", "SELECT 0 AND (VALUES('a' COLLATE missing),('b'))"}) {
    SCOPED_TRACE(sql);
    const auto bound = BindOrThrow(sql, catalog);
    EXPECT_TRUE(std::ranges::any_of(bound.collations(), [](const BoundCollation& collation) {
      return CatalogNamesEqual(collation.name, "missing");
    }));
    const auto registered = bound.registered_collations();
    ASSERT_EQ(environment.collations().size(), registered.size());
    EXPECT_FALSE(std::ranges::any_of(
        registered, [](const std::string& name) { return CatalogNamesEqual(name, "missing"); }));
  }
  ExpectBindError("SELECT (1 COLLATE missing)=1", catalog, BindErrorCode::NoSuchCollation,
                  "no such collation sequence: missing");
  ExpectBindError("SELECT 1 COLLATE missing,missing_name", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: missing_name");
}

TEST(StatementBinder, RetainsCollationNamesAcrossEnvironmentRetirementAndOwnerMoves) {
  const std::array cases{
      "SELECT 'x' COLLATE NOCASE",
      "SELECT 1 AS a UNION ALL SELECT 2 AS b ORDER BY b COLLATE NOCASE",
      "INSERT INTO Items(id,Name) VALUES(1,'x' COLLATE NOCASE)",
      "UPDATE Items SET Name='x' COLLATE NOCASE WHERE id=1",
      "DELETE FROM Items WHERE Name='x' COLLATE NOCASE",
  };
  const auto catalog = TestCatalog();
  const auto core = BindEnvironment::Core();
  for (const auto sql : cases) {
    SCOPED_TRACE(sql);
    auto statement = [&] {
      const std::array collations{&NoCaseCollation(), &BinaryCollation()};
      return BindStatementOrThrow(sql, catalog, BindEnvironment{core.functions(), collations, 73});
    }();
    const auto* original = BoundStatementQueryOwner(statement);
    ASSERT_NE(nullptr, original);
    const auto names = original->registered_collations();
    ASSERT_EQ(2U, names.size());
    auto moved = std::move(statement);
    const auto* owner = BoundStatementQueryOwner(moved);
    ASSERT_NE(nullptr, owner);
    EXPECT_EQ(73U, owner->registration_generation());
    EXPECT_EQ(names.data(), owner->registered_collations().data());
    EXPECT_EQ("NOCASE", names[0]);
    EXPECT_EQ("BINARY", names[1]);
  }
}

TEST(Binder, KeepsNestedQueriesInReservedCoreRangesAndStatementGlobalArenas) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT id FROM Items WHERE id=:one) AS x,(SELECT 7) AS y FROM Items AS parent "
      "UNION ALL SELECT (VALUES(8)),EXISTS(SELECT sum(id) FROM Items)",
      TestCatalog());
  ASSERT_EQ(5U, bound.query_count());
  ASSERT_EQ(6U, bound.query_cores().size());
  EXPECT_EQ(0U, bound.root_query().core_begin);
  EXPECT_EQ(2U, bound.root_query().core_count);
  ASSERT_EQ(1U, bound.parameters().size());
  EXPECT_EQ(":one", bound.parameters()[0].name);
  for (std::uint32_t index = 1; index < 5U; ++index) {
    const BoundQueryView query{bound, BoundQueryId{index}};
    EXPECT_TRUE(query.valid());
    EXPECT_EQ(index + 1U, query.query().core_begin);
    EXPECT_EQ(1U, query.query().core_count);
    EXPECT_EQ(bound.expressions().data(), query.expressions().data());
    EXPECT_EQ(bound.source_columns().data(), query.source_columns().data());
    EXPECT_EQ(bound.parameters().data(), query.parameters().data());
    ASSERT_NE(nullptr, query.limit());
  }
  const auto& parent = std::get<BoundSelectCore>(bound.query_cores()[0]);
  const auto& first_child = std::get<BoundSelectCore>(bound.query_cores()[2]);
  const auto& last_child = std::get<BoundSelectCore>(bound.query_cores()[5]);
  EXPECT_EQ(BoundSourceId{0}, parent.table_sources[0].id);
  EXPECT_EQ(BoundSourceId{1}, first_child.table_sources[0].id);
  EXPECT_EQ(BoundSourceId{2}, last_child.table_sources[0].id);
  EXPECT_FALSE(parent.aggregate.has_value());
  ASSERT_TRUE(last_child.aggregate.has_value());
  EXPECT_EQ(BoundQueryDestination::Exists, bound.query(BoundQueryId{4}).destination);
}

TEST(Binder, PublishesScalarAffinityAndTypeWithoutBorrowingChildCollation) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT Name FROM Items),(SELECT id FROM Items WHERE 0),EXISTS(SELECT id,Name FROM "
      "Items)",
      TestCatalog());
  ASSERT_EQ(3U, bound.result_columns().size());
  EXPECT_EQ("TEXT", bound.result_columns()[0].declared_type);
  EXPECT_EQ(TypeAffinity::Text, bound.result_columns()[0].affinity);
  EXPECT_EQ("INTEGER", bound.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, bound.result_columns()[1].affinity);
  EXPECT_EQ(std::nullopt, ResultExpression(bound, 0).properties.collation);
  EXPECT_EQ(std::nullopt, bound.result_columns()[2].declared_type);
  EXPECT_FALSE(ResultExpression(bound, 2).properties.contains_aggregate);
  const BoundSelect values = BindOrThrow("VALUES((SELECT id FROM Items))", TestCatalog());
  EXPECT_EQ("INTEGER", values.result_columns()[0].declared_type);
}

TEST(Binder, DerivesResultValueDemandFromDestinationAndSetConsumers) {
  const auto catalog = TestCatalog();
  struct Case {
    std::string_view suffix;
    bool compares_values;
  };
  for (const bool scalar : {false, true}) {
    SCOPED_TRACE(scalar);
    for (const Case& test_case :
         {Case{"", false}, Case{" LIMIT 1 OFFSET 1", false}, Case{" UNION SELECT 'other'", false},
          Case{" UNION ALL SELECT 'other'", false}, Case{" INTERSECT SELECT 'other'", true},
          Case{" EXCEPT SELECT 'other'", true},
          Case{" UNION SELECT 'other' LIMIT 1 OFFSET 1", true},
          Case{" UNION ALL SELECT 'other' LIMIT 1 OFFSET 1", false}}) {
      SCOPED_TRACE(test_case.suffix);
      const BoundSelect bound =
          BindOrThrow(std::string{scalar ? "SELECT (" : "SELECT EXISTS("} +
                          "SELECT Name AS x FROM Items WHERE EXISTS(SELECT x)" +
                          std::string{test_case.suffix} + ")",
                      catalog);
      EXPECT_TRUE(BoundQueryRequiresResultValues(bound.root_query(), bound.expressions()));
      EXPECT_EQ(scalar || test_case.compares_values,
                BoundQueryRequiresResultValues(bound.query(BoundQueryId{1}), bound.expressions()));
    }
  }
}

TEST(Binder, ChecksScalarWidthParentAliasesAndMutationQueryFeatures) {
  const auto catalog = TestCatalog();
  ExpectBindError("SELECT (SELECT id,Name FROM Items)", catalog, BindErrorCode::ColumnCountMismatch,
                  "sub-select returns 2 columns - expected 1");
  ExpectBindError("SELECT id AS x,(SELECT x) FROM Items", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: x");
  ExpectBindError("SELECT (SELECT x),1 AS x", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: x");
  EXPECT_TRUE(
      BindSelectStatement(
          ParseTree("SELECT (SELECT Name) AS x FROM Items WHERE (SELECT x) IS NOT NULL"), catalog)
          .has_value());
  const BoundSelect outer =
      BindOrThrow("SELECT (SELECT sum(parent.Score)) FROM Items parent", catalog);
  ASSERT_EQ(2U, outer.query_count());
  const auto& outer_core = std::get<BoundSelectCore>(outer.query_cores()[0]);
  const auto& child_core = std::get<BoundSelectCore>(outer.query_cores()[1]);
  ASSERT_TRUE(outer_core.aggregate.has_value());
  EXPECT_EQ(1U, outer_core.aggregate->invocations.size());
  EXPECT_FALSE(child_core.aggregate.has_value());
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT Items.Score)", catalog,
                           BindErrorCode::UnsupportedFeature, ErrorCode::Generic,
                           "mutation-target correlated subqueries");
}

TEST(StatementBinder, RetainsOneMutationQueryOwnerAndTargetOnlySourceViewAcrossMoves) {
  const auto catalog = MutationCatalog();
  auto statement = BindStatementOrThrow(
      "UPDATE Items SET Name=(SELECT (SELECT inner_q.Name) FROM Items inner_q "
      "WHERE inner_q.id=?1),Score=(SELECT max(Score) FROM Items) "
      "WHERE id>?2 AND EXISTS(SELECT ?3)",
      catalog);
  const BoundSelect* owner = BoundStatementQueryOwner(statement);
  ASSERT_NE(nullptr, owner);
  ASSERT_EQ(5U, owner->query_count());
  EXPECT_EQ(0U, owner->root_query().core_count);
  ASSERT_TRUE(owner->table_sources().empty());
  EXPECT_FALSE(owner->where_expression().has_value());
  const BoundQueryView anchor{*owner};
  EXPECT_TRUE(anchor.table_sources().empty());
  EXPECT_FALSE(anchor.where_expression().has_value());
  EXPECT_TRUE(owner->query(BoundQueryId{1}).captures.empty());
  ASSERT_EQ(1U, owner->query(BoundQueryId{2}).captures.size());
  EXPECT_EQ(BoundQueryId{1}, owner->query(BoundQueryId{2}).parent);
  EXPECT_EQ(BoundQueryId{0}, owner->query(BoundQueryId{3}).parent);
  EXPECT_EQ(3U, owner->parameters().size());
  ASSERT_EQ(1U, owner->aggregate_invocations().size());
  EXPECT_EQ(BoundQueryId{3}, owner->aggregate_invocations()[0].owner);
  auto moved = std::move(statement);
  EXPECT_EQ(nullptr, BoundStatementQueryOwner(statement));
  EXPECT_EQ(owner, BoundStatementQueryOwner(moved));
  const auto& update = std::get<BoundUpdate>(moved);
  EXPECT_EQ(owner->expressions().data(), update.expressions().data());
  EXPECT_EQ(owner->parameters().data(), update.parameters().data());
  EXPECT_EQ(owner->catalog(), update.catalog());
  EXPECT_EQ(3U, update.source_columns().size());
  EXPECT_GT(owner->source_columns().size(), update.source_columns().size());
  for (const auto& core : owner->query_cores()) {
    if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
      for (const auto& source : select->table_sources) {
        EXPECT_NE(update.source_columns()[0].source, source.id);
      }
    }
  }
  ASSERT_TRUE(update.where_expression().has_value());
  EXPECT_TRUE(BoundExpressionContainsQuery(update.expressions(), *update.where_expression()));
}

TEST(StatementBinder, KeepsMutationQueryErrorsAndBindingOnlyCaptureBoundariesExplicit) {
  const auto catalog = MutationCatalog();
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT id,Name FROM Items)", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "sub-select returns 2 columns - expected 1");
  ExpectStatementBindError("DELETE FROM Items WHERE EXISTS(SELECT missing FROM Items)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing");
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT sum(Items.Score))", catalog,
                           BindErrorCode::AggregateMisuse, ErrorCode::Generic,
                           "misuse of aggregate function sum()");
  ExpectStatementBindError(
      "DELETE FROM Items WHERE EXISTS(SELECT Items.Score FROM Items inner_q WHERE 0)", catalog,
      BindErrorCode::UnsupportedFeature, ErrorCode::Generic,
      "mutation-target correlated subqueries");
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT 1 LIMIT Items.id)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: Items.id");
}

TEST(StatementBinder, PreservesNativeUpdateNameAndRequiredValueDiagnosticPhases) {
  const auto catalog = MutationCatalog();
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2),id=(SELECT missing_rhs)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing_rhs");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2),id=(SELECT 1,2,3)", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "sub-select returns 3 columns - expected 1");
  ExpectStatementBindError("UPDATE Items SET missing_target=(SELECT 1,2)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing_target");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2) WHERE missing_rhs", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing_rhs");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2) WHERE ('a' COLLATE missing)='A'",
                           catalog, BindErrorCode::NoSuchCollation, ErrorCode::Generic,
                           "no such collation sequence: missing");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2) WHERE 0", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "sub-select returns 2 columns - expected 1");
}

TEST(Binder, PreservesDependencyNodeOrderPruningAndImmediateAbort) {
  const BoundSelect bound = BindOrThrow("SELECT (Id+?1)*(Score+?2) FROM Items", TestCatalog());
  const BoundExpressionId root = bound.result_columns().front().expression;
  const auto& multiply = std::get<BoundBinaryExpression>(bound.expression(root).payload);
  const auto& left = std::get<BoundBinaryExpression>(bound.expression(multiply.left).payload);
  const auto& right = std::get<BoundBinaryExpression>(bound.expression(multiply.right).payload);
  using Control = binder_detail::ExpressionWalkControl;
  std::vector<BoundExpressionId> nodes;
  std::vector<BoundExpressionId> sources;
  const auto captures = [](BoundQueryId) -> std::optional<std::span<const BoundQueryCapture>> {
    return std::nullopt;
  };
  for (const auto dependency : {BoundSourceDependency::Binding, BoundSourceDependency::Value}) {
    const auto run = [&](Control left_control, bool accept_source) {
      nodes.clear();
      sources.clear();
      auto visitor = [&](const BoundQueryCapture& capture) {
        const auto& source = std::get<BoundSourceCapture>(capture);
        sources.push_back(source.value.value());
        return accept_source;
      };
      const auto node = [&](BoundExpressionId id, const BoundExpression&) {
        nodes.push_back(id);
        return id == multiply.left ? left_control : Control::Continue;
      };
      return binder_detail::VisitQueryDependencies(bound.expressions(), bound.source_columns(),
                                                   root, captures, dependency, visitor, node);
    };
    EXPECT_TRUE(run(Control::Continue, true));
    EXPECT_EQ((std::vector{root, multiply.left, left.left, left.right, multiply.right, right.left,
                           right.right}),
              nodes);
    EXPECT_EQ((std::vector{left.left, right.left}), sources);
    EXPECT_TRUE(run(Control::Prune, true));
    EXPECT_EQ((std::vector{root, multiply.left, multiply.right, right.left, right.right}), nodes);
    EXPECT_EQ((std::vector{right.left}), sources);
    EXPECT_FALSE(run(Control::Abort, true));
    EXPECT_EQ((std::vector{root, multiply.left}), nodes);
    EXPECT_TRUE(sources.empty());
    EXPECT_FALSE(run(Control::Continue, false));
    EXPECT_EQ((std::vector{root, multiply.left, left.left}), nodes);
    EXPECT_EQ((std::vector{left.left}), sources);
  }
}

TEST(Binder, ObservesAliasContextBeforeItsTargetAndTreatsQueriesAsTerminals) {
  const BoundSelect bound =
      BindOrThrow("SELECT 1 AS x FROM Items WHERE (SELECT (SELECT x))>0", TestCatalog());
  const auto& core =
      std::get<BoundSelectCore>(bound.query_cores()[bound.query(BoundQueryId{2}).core_begin]);
  const BoundExpressionId root = core.result_columns.front().expression;
  const auto& alias = std::get<BoundAliasReferenceExpression>(bound.expression(root).payload);
  ASSERT_TRUE(alias.context.has_value());
  using Event = std::variant<BoundExpressionId, BoundQueryId>;
  using Control = binder_detail::ExpressionWalkControl;
  std::vector<Event> events;
  const auto captures = [](BoundQueryId) -> std::optional<std::span<const BoundQueryCapture>> {
    return std::nullopt;
  };
  const auto run = [&](Control root_control, bool accept_context) {
    events.clear();
    auto visitor = [&](const BoundQueryCapture& capture) {
      events.emplace_back(std::get<BoundQueryContextCapture>(capture).query);
      return accept_context;
    };
    const auto node = [&](BoundExpressionId id, const BoundExpression&) {
      events.emplace_back(id);
      return id == root ? root_control : Control::Continue;
    };
    return binder_detail::VisitQueryDependencies(bound.expressions(), bound.source_columns(), root,
                                                 captures, BoundSourceDependency::Binding, visitor,
                                                 node);
  };
  EXPECT_TRUE(run(Control::Continue, true));
  EXPECT_EQ((std::vector<Event>{root, *alias.context, alias.target}), events);
  EXPECT_TRUE(run(Control::Prune, true));
  EXPECT_EQ((std::vector<Event>{root}), events);
  EXPECT_FALSE(run(Control::Continue, false));
  EXPECT_EQ((std::vector<Event>{root, *alias.context}), events);

  std::size_t visited = 0;
  auto visitor = [&visited](const BoundQueryCapture&) {
    ++visited;
    return true;
  };
  const auto& first =
      std::get<BoundSelectCore>(bound.query_cores()[bound.query(BoundQueryId{1}).core_begin]);
  EXPECT_FALSE(binder_detail::VisitQueryDependencies(
      bound.expressions(), bound.source_columns(), first.result_columns.front().expression,
      captures, BoundSourceDependency::Binding, visitor));
  EXPECT_EQ(0U, visited);
  EXPECT_FALSE(binder_detail::VisitQueryDependencies(
      bound.expressions(), bound.source_columns(),
      BoundExpressionId{static_cast<std::uint32_t>(bound.expressions().size())}, captures,
      BoundSourceDependency::Binding, visitor));
  EXPECT_EQ(0U, visited);
}

TEST(Binder, PublishesTransitiveCapturesAndPreservesDiscardedBindingDependencies) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT (SELECT o.Name||i.Name) FROM Items i WHERE i.id=o.id),"
      "EXISTS(SELECT o.Score ORDER BY (SELECT o.Name)),(VALUES(o._rowid_)) FROM Items o",
      TestCatalog());
  ASSERT_EQ(5U, bound.query_count());
  EXPECT_TRUE(bound.root_query().captures.empty());
  const std::array parents{BoundQueryId{0}, BoundQueryId{1}, BoundQueryId{0}, BoundQueryId{0}};
  const std::array<std::size_t, 4> counts{2, 2, 2, 1};
  for (std::uint32_t index = 1; index < bound.query_count(); ++index) {
    const BoundQuery& query = bound.query(BoundQueryId{index});
    EXPECT_EQ(parents[index - 1U], query.parent);
    ASSERT_EQ(counts[index - 1U], query.captures.size());
    for (const BoundQueryCapture& dependency : query.captures) {
      const auto* captured = std::get_if<BoundSourceCapture>(&dependency);
      ASSERT_NE(nullptr, captured);
      const BoundSourceCapture& capture = *captured;
      if (index == 3U) {
        EXPECT_FALSE(capture.value.has_value());
      } else {
        ASSERT_TRUE(capture.value.has_value());
        EXPECT_EQ(capture.identity, BoundSourceLeafIdentityOf(bound.expression(*capture.value),
                                                              bound.source_columns()));
      }
    }
  }
  EXPECT_EQ(BoundSourceId{0},
            std::get<BoundSourceCapture>(bound.query(BoundQueryId{1}).captures[0]).identity.source);
  EXPECT_EQ(BoundSourceId{1},
            std::get<BoundSourceCapture>(bound.query(BoundQueryId{2}).captures[1]).identity.source);
  EXPECT_TRUE(bound.query(BoundQueryId{3}).order_by.empty());
  EXPECT_TRUE(
      std::get<BoundSourceCapture>(bound.query(BoundQueryId{4}).captures[0]).identity.is_rowid());

  const auto captures =
      [&bound](BoundQueryId query) -> std::optional<std::span<const BoundQueryCapture>> {
    if (query.value() >= bound.query_count()) {
      return std::nullopt;
    }
    return std::span<const BoundQueryCapture>{bound.query(query).captures};
  };
  for (const BoundSourceDependency dependency :
       {BoundSourceDependency::Binding, BoundSourceDependency::Value}) {
    std::size_t visited = 0;
    auto visitor = [&](const BoundSourceLeafIdentity&, std::optional<BoundExpressionId>) {
      ++visited;
      return true;
    };
    EXPECT_TRUE(binder_detail::VisitSourceLeaves(bound.expressions(), bound.source_columns(),
                                                 bound.result_columns()[1].expression, captures,
                                                 dependency, visitor));
    EXPECT_EQ(dependency == BoundSourceDependency::Binding ? 2U : 0U, visited);
    EXPECT_FALSE(binder_detail::VisitSourceLeaves(
        bound.expressions(), bound.source_columns(),
        BoundExpressionId{static_cast<std::uint32_t>(bound.expressions().size())}, captures,
        dependency, visitor));
  }
}

TEST(Binder, PropagatesFieldFreeAliasContextWithoutCapturingItsDefiningQuery) {
  const auto catalog = TestCatalog();
  const BoundSelect transitive =
      BindOrThrow("SELECT 1 AS x FROM Items WHERE (SELECT (SELECT x))>0", catalog);
  ASSERT_EQ(3U, transitive.query_count());
  EXPECT_TRUE(transitive.root_query().captures.empty());
  EXPECT_EQ(BoundQueryId{0}, transitive.query(BoundQueryId{1}).parent);
  EXPECT_EQ(BoundQueryId{1}, transitive.query(BoundQueryId{2}).parent);
  ASSERT_EQ(1U, transitive.query(BoundQueryId{1}).captures.size());
  ASSERT_EQ(1U, transitive.query(BoundQueryId{2}).captures.size());
  for (const BoundQueryId query : {BoundQueryId{1}, BoundQueryId{2}}) {
    const auto* context =
        std::get_if<BoundQueryContextCapture>(&transitive.query(query).captures[0]);
    ASSERT_NE(nullptr, context);
    EXPECT_EQ(BoundQueryId{0}, context->query);
  }

  const BoundSelect private_owner =
      BindOrThrow("SELECT (SELECT 1 AS x WHERE (SELECT x)>0)", catalog);
  ASSERT_EQ(3U, private_owner.query_count());
  EXPECT_TRUE(private_owner.root_query().captures.empty());
  EXPECT_TRUE(private_owner.query(BoundQueryId{1}).captures.empty());
  ASSERT_EQ(1U, private_owner.query(BoundQueryId{2}).captures.size());
  const auto* context =
      std::get_if<BoundQueryContextCapture>(&private_owner.query(BoundQueryId{2}).captures[0]);
  ASSERT_NE(nullptr, context);
  EXPECT_EQ(BoundQueryId{1}, context->query);
}

TEST(Binder, ReusesOriginalAliasSourcesAndRetainsDiscardedContextWithoutValueIds) {
  const auto catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    BoundQueryId child;
  };
  for (const Case& test_case : {
           Case{"SELECT o.Name AS x FROM Items o "
                "WHERE (SELECT x FROM Items o LIMIT 1) IS NOT NULL",
                BoundQueryId{1}},
           Case{"SELECT o.Name||o.Name AS x FROM Items o WHERE (SELECT x) IS NOT NULL",
                BoundQueryId{1}},
           Case{"SELECT (SELECT 1),o.Name AS x FROM Items o WHERE (SELECT x) IS NOT NULL",
                BoundQueryId{2}},
           Case{"SELECT o.*,(SELECT 1),o.Name AS x FROM Items o "
                "WHERE (SELECT x) IS NOT NULL",
                BoundQueryId{2}},
           Case{"SELECT o.*,(SELECT 1),o.Name AS x FROM Items o "
                "WHERE (SELECT x) IS NOT NULL "
                "UNION ALL SELECT *,1,Name FROM Items ORDER BY 7",
                BoundQueryId{2}},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BoundSelect bound = BindOrThrow(test_case.sql, catalog);
    const BoundQuery& query = bound.query(test_case.child);
    ASSERT_EQ(2U, query.captures.size());
    const auto& context = std::get<BoundQueryContextCapture>(query.captures.at(0));
    const auto& source = std::get<BoundSourceCapture>(query.captures.at(1));
    EXPECT_EQ(BoundQueryId{0}, context.query);
    EXPECT_EQ(BoundSourceId{0}, source.identity.source);
    EXPECT_TRUE(source.value.has_value());
  }
  const BoundSelect discarded = BindOrThrow(
      "SELECT o.Name AS x FROM Items o WHERE EXISTS(SELECT x ORDER BY (SELECT x) LIMIT 1)",
      catalog);
  ASSERT_EQ(2U, discarded.query_count());
  const BoundQuery& query = discarded.query(BoundQueryId{1});
  ASSERT_EQ(2U, query.captures.size());
  EXPECT_TRUE(query.order_by.empty());
  const auto& context = std::get<BoundQueryContextCapture>(query.captures.at(0));
  const auto& source = std::get<BoundSourceCapture>(query.captures.at(1));
  EXPECT_EQ(BoundQueryId{0}, context.query);
  EXPECT_EQ(BoundSourceId{0}, source.identity.source);
  EXPECT_FALSE(source.value.has_value());
}

TEST(Binder, PreservesOuterAliasVisibilityPrecedenceAndScopeBarriers) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT Name AS x,id AS x FROM Items WHERE (SELECT x) IS NOT NULL",
           "SELECT 1 AS x FROM Items WHERE (SELECT 2 AS id WHERE (SELECT id)=2)=2",
           "SELECT \"later\" AS x,id AS later FROM Items WHERE (SELECT x)='later'",
           "SELECT id AS x FROM Items WHERE EXISTS(SELECT x ORDER BY x LIMIT 1)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  for (const std::string_view sql : {
           "SELECT Name AS x FROM Items o WHERE (SELECT o.x) IS NOT NULL",
           "SELECT Name AS x FROM Items WHERE (SELECT 1 LIMIT x)>0",
           "SELECT Name AS x FROM Items WHERE (SELECT 1 LIMIT (SELECT x))>0",
           "SELECT Name AS x FROM Items WHERE (SELECT 1 LIMIT 1 OFFSET (SELECT x))>0",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::NoSuchColumn, rejected.error().code);
  }
}

TEST(Binder, PreservesOuterAggregateAliasClauseOwnership) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT sum(Score) AS x FROM Items WHERE (SELECT x)>0",
           "SELECT sum(Score) AS x FROM Items GROUP BY (SELECT x)",
           "SELECT sum(a.Score) AS x FROM Items a JOIN Items b ON (SELECT x)=b.id",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::AggregateMisuse,
                    "misuse of aggregate function through result alias");
  }
  for (const std::string_view sql : {
           "SELECT sum(Score) AS x FROM Items HAVING (SELECT x)>0",
           "SELECT sum(Score) AS x FROM Items ORDER BY (SELECT x)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
}

TEST(Binder, ChecksAliasTargetWidthBeforeTheQueryDefinitionBoundary) {
  const auto catalog = TestCatalog();
  ExpectBindError("SELECT EXISTS(SELECT (SELECT 1,2) AS x WHERE EXISTS(SELECT x))", catalog,
                  BindErrorCode::ColumnCountMismatch, "row value misused");
  ExpectBindError("SELECT EXISTS(SELECT *,(SELECT 1,2) AS x FROM Items WHERE EXISTS(SELECT x))",
                  catalog, BindErrorCode::ColumnCountMismatch, "row value misused");
  for (const std::string_view sql : {
           "SELECT (SELECT 1) AS x WHERE (SELECT x)>0",
           "SELECT coalesce(1,(SELECT 1)) AS x WHERE (SELECT x)>0",
           "SELECT o.*,(SELECT 1),coalesce(1,(SELECT 2)) AS x FROM Items o "
           "WHERE (SELECT x)>0",
           "SELECT *,EXISTS(SELECT 1) AS x FROM Items WHERE (SELECT x)>0",
           "SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x WHERE EXISTS(SELECT x))",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  ExpectBindError("SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x WHERE (SELECT x)>0)", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
}

TEST(Binder, InstantiatesQueryContainingResultReferencesWithFreshOwners) {
  const auto catalog = TestCatalog();
  const BoundSelect local = BindOrThrow("SELECT (SELECT 1) AS x FROM Items WHERE x+x>0", catalog);
  ASSERT_EQ(4U, local.query_count());
  for (const BoundQueryId query : {BoundQueryId{1}, BoundQueryId{2}, BoundQueryId{3}}) {
    EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, local.query(query).parent);
  }
  const auto* original = std::get_if<BoundSubqueryExpression>(
      &local.expression(local.result_columns()[0].expression).payload);
  ASSERT_NE(nullptr, original);
  EXPECT_EQ(BoundQueryId{1}, original->query);

  const BoundSelect shadowed = BindOrThrow(
      "SELECT (SELECT o.Name) AS x FROM Items o "
      "WHERE (SELECT x FROM Items o WHERE o.id=1) IS NOT NULL",
      catalog);
  ASSERT_EQ(4U, shadowed.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, shadowed.query(BoundQueryId{2}).parent);
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{2}}, shadowed.query(BoundQueryId{3}).parent);
  ASSERT_EQ(1U, shadowed.query(BoundQueryId{3}).captures.size());
  const auto* captured =
      std::get_if<BoundSourceCapture>(&shadowed.query(BoundQueryId{3}).captures.front());
  ASSERT_NE(nullptr, captured);
  EXPECT_EQ(BoundSourceId{0}, captured->identity.source);

  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT EXISTS("
                                    "SELECT coalesce(1,(SELECT 1,2)) AS x WHERE EXISTS(SELECT x))"),
                          catalog)
          .has_value());
  ExpectBindError("SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x WHERE x)", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");

  for (const std::string_view sql : {
           "SELECT coalesce((SELECT NULL),\"later\") AS x,Name AS later "
           "FROM Items WHERE (SELECT x)='later'",
           "SELECT coalesce((SELECT NULL),true) AS x FROM Items "
           "WHERE (SELECT 0 AS true WHERE x=1)=0",
           "SELECT EXISTS(SELECT coalesce((SELECT NULL),(1 COLLATE missing)=2) AS x "
           "WHERE EXISTS(SELECT x))",
           "SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x ORDER BY x+0)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  ExpectBindError(
      "SELECT EXISTS(SELECT coalesce((SELECT NULL),(1 COLLATE missing)=2) AS x WHERE x=0)", catalog,
      BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT EXISTS(SELECT ((1 COLLATE missing)=2) AS x WHERE x)", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT EXISTS(SELECT Value=1 FROM CustomCollation GROUP BY 1)", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT EXISTS(SELECT (SELECT 1,2) INTERSECT SELECT 1)", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
  for (const std::string_view sql : {
           "SELECT EXISTS(VALUES((SELECT 1,2)))",
           "SELECT EXISTS(VALUES((1 COLLATE missing)=2))",
           "SELECT EXISTS(VALUES(1),((SELECT 1,2)))",
           "SELECT EXISTS(SELECT sum(id) FROM Items INTERSECT SELECT 1)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  ExpectBindError("SELECT EXISTS(VALUES((SELECT 1,2)) INTERSECT VALUES(1))", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
  ExpectBindError(
      "SELECT EXISTS(VALUES(1,Value=1),((SELECT 1,2),1) INTERSECT VALUES(1,1)) "
      "FROM CustomCollation",
      catalog, BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  for (const std::string_view sql : {
           "SELECT (SELECT 1) AS x,(SELECT x)",
           "SELECT (SELECT 1) AS x FROM Items o WHERE (SELECT o.x)>0",
           "SELECT (SELECT 1) AS x FROM Items WHERE (SELECT 1 LIMIT x)>0",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::NoSuchColumn, rejected.error().code);
  }
}

TEST(Binder, PreservesQueryCopyOrderingGroupingAndValidatedDepth) {
  const auto catalog = TestCatalog();
  const BoundSelect direct = BindOrThrow("SELECT (SELECT 1) AS x ORDER BY x", catalog);
  EXPECT_EQ(2U, direct.query_count());
  const BoundSelect ordered = BindOrThrow("SELECT (SELECT 1) AS x ORDER BY x+0", catalog);
  EXPECT_EQ(3U, ordered.query_count());
  const BoundSelect nested_order =
      BindOrThrow("SELECT (SELECT 1) AS x ORDER BY (SELECT x)", catalog);
  ASSERT_EQ(4U, nested_order.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{2}},
            nested_order.query(BoundQueryId{3}).parent);

  const BoundSelect grouped =
      BindOrThrow("SELECT (SELECT 1),count() FROM Items GROUP BY 1,1", catalog);
  ASSERT_EQ(4U, grouped.query_count());
  const auto& core = std::get<BoundSelectCore>(grouped.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  ASSERT_EQ(2U, core.aggregate->group_by.size());
  const auto copied_query = [&](BoundExpressionId expression) {
    const auto* alias =
        std::get_if<BoundAliasReferenceExpression>(&grouped.expression(expression).payload);
    EXPECT_NE(nullptr, alias);
    const BoundExpressionId target = alias == nullptr ? expression : alias->target;
    const auto* query = std::get_if<BoundSubqueryExpression>(&grouped.expression(target).payload);
    EXPECT_NE(nullptr, query);
    return query == nullptr ? BoundQueryId{0} : query->query;
  };
  EXPECT_EQ(BoundQueryId{2}, copied_query(core.aggregate->group_by[0].expression));
  EXPECT_EQ(BoundQueryId{3}, copied_query(core.aggregate->group_by[1].expression));
  EXPECT_EQ(std::optional<std::size_t>{0}, core.aggregate->group_by[0].result_column);
  EXPECT_EQ(std::optional<std::size_t>{0}, core.aggregate->group_by[1].result_column);
  EXPECT_TRUE(core.aggregate->group_by[0].ordinal_reference);
  EXPECT_TRUE(core.aggregate->group_by[1].ordinal_reference);

  const auto nested = [](std::string expression, std::size_t depth) {
    for (std::size_t index = 0; index < depth; ++index) {
      expression = "(SELECT " + expression + ")";
    }
    return expression;
  };
  const std::string accepted =
      "SELECT " + nested("1", 43) + " AS x FROM Items WHERE " + nested("x", 43) + ">0";
  EXPECT_TRUE(BindSelectStatement(ParseTree(accepted), catalog).has_value());
  for (const std::pair<std::size_t, std::size_t> depths :
       {std::pair{44U, 1U}, std::pair{1U, 44U}}) {
    const std::string rejected = "SELECT " + nested("1", depths.first) + " AS x FROM Items WHERE " +
                                 nested("x", depths.second) + ">0";
    const auto bound = BindSelectStatement(ParseTree(rejected), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, bound.error().code);
  }
}

TEST(Binder, RegistersDirectQueryAggregateOrderingBeforeHaving) {
  const auto catalog = TestCatalog();
  const BoundSelect bound = BindOrThrow(
      "SELECT sum((SELECT 1)) AS x FROM Items "
      "HAVING sum((SELECT 2))>0 ORDER BY x",
      catalog);
  ASSERT_EQ(4U, bound.query_count());
  const auto& core = std::get<BoundSelectCore>(bound.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  ASSERT_EQ(3U, core.aggregate->invocations.size());
  EXPECT_EQ(2U, core.aggregate->having_invocation_begin);

  const auto invocation_query = [](const BoundSelect& select, BoundAggregateInvocationId id) {
    const BoundAggregateInvocation& invocation = select.aggregate_invocations()[id.value()];
    EXPECT_EQ(1U, invocation.arguments.size());
    if (invocation.arguments.empty()) {
      return BoundQueryId{0};
    }
    const auto* query =
        std::get_if<BoundSubqueryExpression>(&select.expression(invocation.arguments[0]).payload);
    EXPECT_NE(nullptr, query);
    return query == nullptr ? BoundQueryId{0} : query->query;
  };
  EXPECT_EQ(BoundQueryId{1}, invocation_query(bound, core.aggregate->invocations[0]));
  EXPECT_EQ(BoundQueryId{3}, invocation_query(bound, core.aggregate->invocations[1]));
  EXPECT_EQ(BoundQueryId{2}, invocation_query(bound, core.aggregate->invocations[2]));
  for (const BoundQueryId query : {BoundQueryId{1}, BoundQueryId{2}, BoundQueryId{3}}) {
    EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, bound.query(query).parent);
  }

  const auto* ordering_reference = std::get_if<BoundAliasReferenceExpression>(
      &bound.expression(bound.order_by().front().expression).payload);
  ASSERT_NE(nullptr, ordering_reference);
  EXPECT_EQ(core.result_columns.front().expression, ordering_reference->target);

  const BoundSelect sibling =
      BindOrThrow("SELECT sum(Id)+(SELECT 1) AS x FROM Items ORDER BY x", catalog);
  ASSERT_EQ(3U, sibling.query_count());
  const auto& sibling_core = std::get<BoundSelectCore>(sibling.query_cores().front());
  ASSERT_TRUE(sibling_core.aggregate.has_value());
  EXPECT_EQ(1U, sibling_core.aggregate->invocations.size());
  EXPECT_EQ(1U, sibling_core.aggregate->having_invocation_begin);
  ExpectBindError("SELECT sum((SELECT 1)) AS x FROM Items ORDER BY x", catalog,
                  BindErrorCode::AggregateTermLimitExceeded, "too many aggregate terms",
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 1});
}

TEST(Binder, RegistersCompoundQueryAggregateOrderingPerOwningCore) {
  const auto catalog = TestCatalog();
  const BoundSelect bound = BindOrThrow(
      "SELECT sum((SELECT a.Score)) AS x FROM Items a "
      "UNION ALL SELECT sum((SELECT b.Id)) FROM Items b ORDER BY x",
      catalog);
  ASSERT_EQ(5U, bound.query_count());
  ASSERT_EQ(4U, bound.aggregate_invocations().size());
  EXPECT_TRUE(bound.root_query().captures.empty());

  const auto invocation_query = [](const BoundSelect& select, BoundAggregateInvocationId id) {
    const BoundAggregateInvocation& invocation = select.aggregate_invocations()[id.value()];
    EXPECT_EQ(1U, invocation.arguments.size());
    if (invocation.arguments.empty()) {
      return BoundQueryId{0};
    }
    const auto* query =
        std::get_if<BoundSubqueryExpression>(&select.expression(invocation.arguments[0]).payload);
    EXPECT_NE(nullptr, query);
    return query == nullptr ? BoundQueryId{0} : query->query;
  };
  for (std::size_t core_index = 0; core_index < 2U; ++core_index) {
    const auto& core = std::get<BoundSelectCore>(bound.query_cores()[core_index]);
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_EQ(2U, core.aggregate->invocations.size());
    EXPECT_EQ(2U, core.aggregate->having_invocation_begin);
    ASSERT_EQ(1U, core.table_sources.size());
    ASSERT_EQ(1U, core.aggregate->source_leaves.size());
    const auto retained = BoundSourceLeafIdentityOf(
        bound.expression(core.aggregate->source_leaves.front()), bound.source_columns());
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(core.table_sources.front().id, retained->source);

    const BoundQueryId original = invocation_query(bound, core.aggregate->invocations[0]);
    const BoundQueryId ordering = invocation_query(bound, core.aggregate->invocations[1]);
    EXPECT_EQ(BoundQueryId{static_cast<std::uint32_t>(core_index + 1U)}, original);
    EXPECT_EQ(BoundQueryId{static_cast<std::uint32_t>(core_index + 3U)}, ordering);
    EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, bound.query(ordering).parent);
    ASSERT_EQ(1U, bound.query(ordering).captures.size());
    const auto* capture = std::get_if<BoundSourceCapture>(&bound.query(ordering).captures.front());
    ASSERT_NE(nullptr, capture);
    EXPECT_EQ(core.table_sources.front().id, capture->identity.source);
  }

  const BoundSelect phased = BindOrThrow(
      "SELECT sum((SELECT 1)) AS x FROM Items "
      "HAVING sum((SELECT 2))>0 "
      "UNION ALL SELECT 0 ORDER BY x",
      catalog);
  const auto& left = std::get<BoundSelectCore>(phased.query_cores().front());
  ASSERT_TRUE(left.aggregate.has_value());
  ASSERT_EQ(3U, left.aggregate->invocations.size());
  EXPECT_EQ(2U, left.aggregate->having_invocation_begin);
  EXPECT_EQ(BoundQueryId{1}, invocation_query(phased, left.aggregate->invocations[0]));
  EXPECT_EQ(BoundQueryId{3}, invocation_query(phased, left.aggregate->invocations[1]));
  EXPECT_EQ(BoundQueryId{2}, invocation_query(phased, left.aggregate->invocations[2]));
}

TEST(Binder, ResolvesOuterSourcesWithCanonicalQualificationAndFallbackRules) {
  struct Case {
    std::string_view sql;
    std::size_t captures;
  };
  const auto catalog = TestCatalog();
  for (const Case& test_case : {
           Case{"SELECT (SELECT Name FROM Items i) FROM Items o", 0},
           Case{"SELECT (SELECT o.Name FROM CustomCollation o) FROM Items o", 1},
           Case{"SELECT (SELECT main.o.Name) FROM Items o", 1},
           Case{"SELECT (SELECT \"Name\") FROM Items o", 1},
           Case{"SELECT (SELECT TRUE) FROM Items o", 1},
           Case{"SELECT (VALUES(o.Name),(o.Name)) FROM Items o", 1},
           Case{"SELECT (SELECT o.rowid), (SELECT o._rowid_) FROM Items o", 1},
           Case{"SELECT (SELECT id) FROM Items a FULL JOIN Items b USING(id)", 2},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BoundSelect bound = BindOrThrow(test_case.sql, catalog);
    EXPECT_EQ(test_case.captures, bound.query(BoundQueryId{1}).captures.size());
    EXPECT_TRUE(bound.root_query().captures.empty());
  }
  ExpectBindError("SELECT (SELECT Items.Name) FROM Items o", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: Items.Name");
  ExpectBindError("SELECT (SELECT z.Name FROM Items i) FROM Items o", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: z.Name");
  ExpectBindError("SELECT (SELECT (SELECT Name) FROM Items a JOIN Items b) FROM Items o", catalog,
                  BindErrorCode::AmbiguousColumn, "ambiguous column name: Name");
  for (const std::string_view sql : {
           "SELECT (SELECT 1 LIMIT o.id) FROM Items o",
           "SELECT (SELECT 1 LIMIT (SELECT o.id)) FROM Items o",
           "SELECT (SELECT 1 LIMIT 1 OFFSET (SELECT o.id)) FROM Items o",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchColumn, "no such column: o.id");
  }
}

TEST(Binder, RetainsOwnAggregateBindingLeavesWithoutSnapshottingAncestorInputs) {
  const auto catalog = TestCatalog();
  const BoundSelect representative = BindOrThrow(
      "SELECT count(*),(SELECT o.Name),EXISTS(SELECT o.Score ORDER BY o.rowid) FROM Items o",
      catalog);
  const auto& root = std::get<BoundSelectCore>(representative.query_cores()[0]);
  ASSERT_TRUE(root.aggregate.has_value());
  EXPECT_TRUE(root.aggregate->source_leaves.empty());
  ASSERT_EQ(3U, root.aggregate->representative_leaves.size());
  const std::array columns{BoundSourceColumnId{1}, BoundSourceColumnId{2}, BoundSourceColumnId{3}};
  for (std::size_t index = 0; index < columns.size(); ++index) {
    EXPECT_EQ((BoundSourceLeafIdentity{.source = BoundSourceId{0}, .column = columns[index]}),
              BoundSourceLeafIdentityOf(
                  representative.expression(root.aggregate->representative_leaves[index]),
                  representative.source_columns()));
  }
  const BoundSelect incoming = BindOrThrow(
      "SELECT (SELECT sum(i.Score+o.Score) FROM Items i GROUP BY i.id) FROM Items o", catalog);
  const BoundQueryView child{incoming, BoundQueryId{1}};
  ASSERT_EQ(1U, child.query().captures.size());
  const auto& inner = std::get<BoundSelectCore>(child.query_cores()[0]);
  ASSERT_TRUE(inner.aggregate.has_value());
  ASSERT_EQ(2U, inner.aggregate->source_leaves.size());
  EXPECT_TRUE(inner.aggregate->representative_leaves.empty());
  for (const BoundExpressionId leaf : inner.aggregate->source_leaves) {
    const auto identity =
        BoundSourceLeafIdentityOf(incoming.expression(leaf), incoming.source_columns());
    ASSERT_TRUE(identity.has_value());
    EXPECT_EQ(inner.table_sources[0].id, identity->source);
  }
  const BoundSelect outer =
      BindOrThrow("SELECT (SELECT sum(o.Score) FROM Items i) FROM Items o", catalog);
  const auto& outer_core = std::get<BoundSelectCore>(outer.query_cores()[0]);
  const auto& child_core = std::get<BoundSelectCore>(outer.query_cores()[1]);
  ASSERT_TRUE(outer_core.aggregate.has_value());
  EXPECT_EQ(1U, outer_core.aggregate->invocations.size());
  EXPECT_FALSE(child_core.aggregate.has_value());
}

TEST(Binder, AssignsValuesAggregatesToTheExistingOuterOwner) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT (VALUES(sum(Id))) FROM Items",
           "SELECT (VALUES(sum(Id)),(8)) FROM Items",
           "SELECT (VALUES(8),(sum(Id))) FROM Items",
           "SELECT EXISTS(VALUES(8),(sum(Id))) FROM Items",
           "SELECT 1 OR (VALUES(8),(sum(Id))) FROM Items",
           "SELECT (VALUES(8),(9),(sum(Id))) FROM Items",
           "SELECT (VALUES(Id),(8),(9),(sum(Id))) FROM Items",
           "SELECT (VALUES(8),(sum(1) FILTER(WHERE Id>1))) FROM Items",
           "SELECT (VALUES(8),(group_concat(1 ORDER BY Id))) FROM Items",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    ASSERT_EQ(2U, bound.query_count());
    const auto& outer = std::get<BoundSelectCore>(bound.query_cores()[0]);
    ASSERT_TRUE(outer.aggregate.has_value());
    ASSERT_EQ(1U, outer.aggregate->invocations.size());
    const auto& invocation =
        bound.aggregate_invocations()[outer.aggregate->invocations.front().value()];
    EXPECT_EQ(BoundQueryId{0}, invocation.owner);
    EXPECT_TRUE(invocation.source_anchored);
    EXPECT_TRUE(bound.root_query().captures.empty());
    const BoundQuery& child = bound.query(BoundQueryId{1});
    EXPECT_TRUE(std::holds_alternative<BoundValuesCore>(bound.query_cores()[child.core_begin]));
    EXPECT_TRUE(std::ranges::any_of(child.captures, [](const BoundQueryCapture& capture) {
      const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
      return aggregate != nullptr && aggregate->query == BoundQueryId{0};
    }));
  }

  BoundSelect reparented = [&] {
    const std::string sql = "SELECT (VALUES(8),(sum((SELECT Id)))) FROM Items";
    return BindOrThrow(sql, catalog);
  }();
  const BoundSelect moved = std::move(reparented);
  ASSERT_EQ(3U, moved.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, moved.query(BoundQueryId{2}).parent);

  const BoundSelect nearest =
      BindOrThrow("SELECT (SELECT (VALUES(8),(sum(i.Id))) FROM Items i) FROM Items o", catalog);
  EXPECT_FALSE(std::get<BoundSelectCore>(nearest.query_cores()[0]).aggregate.has_value());
  const BoundQuery& middle = nearest.query(BoundQueryId{1});
  const auto& middle_core = std::get<BoundSelectCore>(nearest.query_cores()[middle.core_begin]);
  ASSERT_TRUE(middle_core.aggregate.has_value());
  ASSERT_EQ(1U, middle_core.aggregate->invocations.size());
  EXPECT_EQ(
      BoundQueryId{1},
      nearest.aggregate_invocations()[middle_core.aggregate->invocations.front().value()].owner);

  ExpectBindError("SELECT (VALUES(8),(sum(missing))) FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");
  ExpectBindError("SELECT (VALUES(8),(sum(Id,Id))) FROM Items", catalog,
                  BindErrorCode::WrongFunctionArity, "wrong number of arguments to function sum()");
  ExpectBindError("SELECT (VALUES(8),(sum(sum(Id)))) FROM Items", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  ExpectBindError("SELECT Id FROM Items GROUP BY (VALUES(8),(sum(Id)))", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
}

TEST(Binder, AssignsAggregatesToTheNearestReferencedQuery) {
  const auto catalog = TestCatalog();

  const BoundSelect direct = BindOrThrow("SELECT (SELECT sum(o.Score)) FROM Items o", catalog);
  ASSERT_EQ(2U, direct.query_count());
  const auto& direct_outer = std::get<BoundSelectCore>(direct.query_cores()[0]);
  const auto& direct_child = std::get<BoundSelectCore>(direct.query_cores()[1]);
  ASSERT_TRUE(direct_outer.aggregate.has_value());
  EXPECT_EQ(1U, direct_outer.aggregate->invocations.size());
  EXPECT_FALSE(direct_child.aggregate.has_value());
  EXPECT_TRUE(direct.root_query().captures.empty());
  ASSERT_EQ(1U, direct.query(BoundQueryId{1}).captures.size());
  const auto* direct_context =
      std::get_if<BoundAggregateContextCapture>(&direct.query(BoundQueryId{1}).captures.front());
  ASSERT_NE(nullptr, direct_context);
  EXPECT_EQ(BoundQueryId{0}, direct_context->query);
  const BoundAggregateInvocation& direct_invocation =
      direct.aggregate_invocations()[direct_outer.aggregate->invocations.front().value()];
  EXPECT_EQ(BoundQueryId{0}, direct_invocation.owner);
  EXPECT_TRUE(direct_invocation.source_anchored);
  const BoundExpressionProperties& direct_properties =
      direct.expression(direct_child.result_columns.front().expression).properties;
  EXPECT_FALSE(direct_properties.contains_aggregate);
  EXPECT_TRUE(direct_properties.references_aggregate);

  const BoundSelect modifier = BindOrThrow(
      "SELECT (SELECT sum(1) FILTER(WHERE o.id>0)),"
      "(SELECT group_concat(1 ORDER BY o.id)) FROM Items o",
      catalog);
  const auto& modifier_outer = std::get<BoundSelectCore>(modifier.query_cores()[0]);
  ASSERT_TRUE(modifier_outer.aggregate.has_value());
  EXPECT_EQ(2U, modifier_outer.aggregate->invocations.size());
  for (std::size_t index = 1; index < modifier.query_count(); ++index) {
    EXPECT_FALSE(std::get<BoundSelectCore>(modifier.query_cores()[index]).aggregate.has_value());
  }

  const BoundSelect local =
      BindOrThrow("SELECT o.id,(SELECT sum(i.id+o.id) FROM Items i) FROM Items o", catalog);
  EXPECT_FALSE(std::get<BoundSelectCore>(local.query_cores()[0]).aggregate.has_value());
  const auto& local_child = std::get<BoundSelectCore>(local.query_cores()[1]);
  ASSERT_TRUE(local_child.aggregate.has_value());
  EXPECT_EQ(
      BoundQueryId{1},
      local.aggregate_invocations()[local_child.aggregate->invocations.front().value()].owner);

  const BoundSelect source_free = BindOrThrow("SELECT o.id,(SELECT sum(1)) FROM Items o", catalog);
  EXPECT_FALSE(std::get<BoundSelectCore>(source_free.query_cores()[0]).aggregate.has_value());
  const auto& source_free_child = std::get<BoundSelectCore>(source_free.query_cores()[1]);
  ASSERT_TRUE(source_free_child.aggregate.has_value());
  const BoundAggregateInvocation& source_free_invocation =
      source_free.aggregate_invocations()[source_free_child.aggregate->invocations.front().value()];
  EXPECT_EQ(BoundQueryId{1}, source_free_invocation.owner);
  EXPECT_FALSE(source_free_invocation.source_anchored);

  const BoundSelect aliases = BindOrThrow(
      "SELECT sum((SELECT 1)) AS x FROM Items "
      "HAVING (SELECT x)>0 ORDER BY (SELECT x)",
      catalog);
  const auto& alias_outer = std::get<BoundSelectCore>(aliases.query_cores()[0]);
  ASSERT_TRUE(alias_outer.aggregate.has_value());
  EXPECT_EQ(3U, alias_outer.aggregate->invocations.size());
  for (std::size_t index = 1; index < aliases.query_count(); ++index) {
    EXPECT_FALSE(std::get<BoundSelectCore>(aliases.query_cores()[index]).aggregate.has_value());
  }
  const BoundSelect repeated_alias =
      BindOrThrow("SELECT sum((SELECT 1)) AS x FROM Items HAVING (SELECT x+x)>0", catalog);
  const auto& repeated_outer = std::get<BoundSelectCore>(repeated_alias.query_cores()[0]);
  ASSERT_TRUE(repeated_outer.aggregate.has_value());
  EXPECT_EQ(3U, repeated_outer.aggregate->invocations.size());
  ExpectBindError("SELECT sum((SELECT 1)) AS x FROM Items HAVING (SELECT x)>0", catalog,
                  BindErrorCode::AggregateTermLimitExceeded, "too many aggregate terms",
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 1});

  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT count(*) AS x FROM Items "
                                            "HAVING (SELECT sum(x))>0"),
                                  catalog)
                  .has_value());
  ExpectBindError("SELECT count(Id) AS x FROM Items HAVING (SELECT sum(x))>0", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  for (const std::string_view expression : {"x+y", "y+x"}) {
    ExpectBindError("SELECT count(*) AS x,count(Id) AS y FROM Items HAVING (SELECT sum(" +
                        std::string{expression} + "))>0",
                    catalog, BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  }
  EXPECT_TRUE(
      BindSelectStatement(
          ParseTree("SELECT (SELECT sum(o.Id) AS x WHERE (SELECT x)>0) FROM Items o"), catalog)
          .has_value());

  const BoundSelect nested =
      BindOrThrow("SELECT (SELECT sum((SELECT o.Id))) FROM Items o", catalog);
  ASSERT_EQ(3U, nested.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, nested.query(BoundQueryId{2}).parent);

  const BoundSelect transitive_order = BindOrThrow(
      "SELECT ("
      "SELECT (SELECT sum(o.Id+(SELECT 1))) AS x ORDER BY x"
      ") FROM Items o",
      catalog);
  const auto& transitive_outer = std::get<BoundSelectCore>(transitive_order.query_cores()[0]);
  ASSERT_TRUE(transitive_outer.aggregate.has_value());
  EXPECT_EQ(2U, transitive_outer.aggregate->invocations.size());

  const BoundSelect joined = BindOrThrow(
      "SELECT (SELECT sum(b.Score)) "
      "FROM Items a LEFT JOIN Items b ON b.Id=a.Id",
      catalog);
  ASSERT_TRUE(std::get<BoundSelectCore>(joined.query_cores()[0]).aggregate.has_value());

  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT count(*) AS x FROM Items o HAVING ("
                                            "SELECT sum(("
                                            "SELECT x UNION ALL "
                                            "SELECT sum(i.Id) FROM Items i ORDER BY sum(Id) LIMIT 1"
                                            "))"
                                            ")>0"),
                                  catalog)
                  .has_value());
  ExpectBindError(
      "SELECT ("
      "SELECT (SELECT sum(o.Id+(SELECT sum(d.Id)))) FROM Items d"
      ") FROM Items o",
      catalog, BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
}

TEST(Binder, PreservesOuterAggregateClauseAndDiscardedOrderingRules) {
  const auto catalog = TestCatalog();
  const BoundSelect discarded =
      BindOrThrow("SELECT EXISTS(SELECT 1 ORDER BY sum(o.Score)) FROM Items o", catalog);
  const auto& outer = std::get<BoundSelectCore>(discarded.query_cores()[0]);
  ASSERT_TRUE(outer.aggregate.has_value());
  EXPECT_EQ(1U, outer.aggregate->invocations.size());
  EXPECT_TRUE(discarded.query(BoundQueryId{1}).order_by.empty());

  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY sum(1)) FROM Items"), catalog)
          .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT (SELECT 1 ORDER BY sum((SELECT 1,2))) FROM Items"), catalog)
                  .has_value());
  ExpectBindError("SELECT (SELECT 1 ORDER BY sum((1 COLLATE missing)=2)) FROM Items", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT (SELECT 1 ORDER BY sum(missing)) FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY "
                                            "sum(1) FILTER(WHERE (SELECT 1,2))) FROM Items"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY "
                                    "sum(1) FILTER(WHERE (1 COLLATE missing)=2)) FROM Items"),
                          catalog)
          .has_value());
  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY "
                                    "group_concat(1 ORDER BY (1 COLLATE missing)=2)) FROM Items"),
                          catalog)
          .has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT sum(Id) FROM Items o "
                                            "HAVING (SELECT 1 GROUP BY sum(o.Id))"),
                                  catalog)
                  .has_value());
  {
    constexpr std::string_view sql =
        "SELECT sum(Id) AS x FROM Items o HAVING (SELECT 1 GROUP BY x)";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::AggregateMisuse,
                    "aggregate functions are not allowed in the GROUP BY clause");
  }
  {
    constexpr std::string_view sql =
        "SELECT sum(Id) AS x FROM Items o HAVING (SELECT x GROUP BY 1)";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::AggregateMisuse,
                    "aggregate functions are not allowed in the GROUP BY clause");
  }
  ExpectBindError("SELECT Id FROM Items o WHERE (SELECT sum(o.Id))>0", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  ExpectBindError("SELECT Id FROM Items o GROUP BY (SELECT sum(o.Id))", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
  ExpectBindError("SELECT EXISTS(SELECT 1 ORDER BY sum((SELECT 1,2)+o.Id)) FROM Items o", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
  {
    constexpr std::string_view sql =
        "SELECT (SELECT 1 ORDER BY sum((SELECT 1,2)+o.Id)) FROM Items o";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::ColumnCountMismatch,
                    "sub-select returns 2 columns - expected 1");
  }
  ExpectBindError("SELECT EXISTS(SELECT 1 ORDER BY sum(((1 COLLATE missing)=2)+o.Id)) FROM Items o",
                  catalog, BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  {
    constexpr std::string_view sql =
        "SELECT (SELECT 1 ORDER BY "
        "sum(1) FILTER(WHERE ((1 COLLATE missing)=2)+o.Id)) FROM Items o";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchCollation,
                    "no such collation sequence: missing");
  }
  const BoundSelect retained_surviving_alias =
      BindOrThrow("SELECT EXISTS(SELECT o.Id AS x ORDER BY sum(x)) FROM Items o", catalog);
  ASSERT_TRUE(
      std::get<BoundSelectCore>(retained_surviving_alias.query_cores()[0]).aggregate.has_value());
  ExpectBindError(
      "SELECT EXISTS("
      "SELECT 1 ORDER BY (SELECT o.Id AS x ORDER BY sum(x))"
      ") FROM Items o",
      catalog, BindErrorCode::UnsupportedFeature,
      "discarded outer aggregate aliases are not supported");
  ExpectBindError(
      "SELECT ("
      "SELECT sum(i.Id+(SELECT sum(o.Id))) AS x FROM Items i "
      "UNION ALL SELECT 0 ORDER BY x"
      ") FROM Items o",
      catalog, BindErrorCode::UnsupportedFeature,
      "compound aggregate ordering replay is not supported");
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT EXISTS("
                                            "SELECT 1 FROM Items i "
                                            "ORDER BY sum(EXISTS(SELECT 1 ORDER BY sum(i.Id)))"
                                            ")"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT o.Id,EXISTS("
                            "SELECT 0 UNION ALL SELECT sum(i.Id) FROM Items i ORDER BY sum(Id)"
                            ") FROM Items o ORDER BY o.Id"),
                  catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT Id AS x FROM Items GROUP BY Id "
                                            "HAVING EXISTS(SELECT 1 ORDER BY sum(x))"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT (SELECT 1 AS y ORDER BY sum(y+o.Id)) FROM Items o"), catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT Id FROM Items o WHERE (SELECT 1 ORDER BY sum(o.Id))"), catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT sum((SELECT 1 ORDER BY sum(o.Id))) FROM Items o"), catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT Id FROM Items o "
                                            "WHERE (SELECT 1 ORDER BY (SELECT sum(o.Id)))"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(
      BindSelectStatement(
          ParseTree("SELECT sum((SELECT 1 ORDER BY (SELECT sum(o.Id)))) FROM Items o"), catalog)
          .has_value());
  const BoundSelect retained_nested =
      BindOrThrow("SELECT (SELECT 1 ORDER BY (SELECT sum(o.Id))) FROM Items o", catalog);
  ASSERT_TRUE(std::get<BoundSelectCore>(retained_nested.query_cores()[0]).aggregate.has_value());
  const BoundSelect retained_across_nested_rollback = BindOrThrow(
      "SELECT ("
      "SELECT 1 ORDER BY EXISTS(SELECT 1 ORDER BY sum(o.Id))"
      ") FROM Items o",
      catalog);
  ASSERT_TRUE(std::get<BoundSelectCore>(retained_across_nested_rollback.query_cores()[0])
                  .aggregate.has_value());

  ASSERT_EQ(1U, discarded.query(BoundQueryId{1}).captures.size());
  const auto* context =
      std::get_if<BoundAggregateContextCapture>(&discarded.query(BoundQueryId{1}).captures.front());
  ASSERT_NE(nullptr, context);
  EXPECT_EQ(BoundQueryId{0}, context->query);
}

TEST(Binder, RetainsDeferredAggregateNamespacesAcrossDiscardedQueries) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id))) FROM Items o",
           "SELECT EXISTS(SELECT 1 ORDER BY (SELECT (SELECT sum(o.Id)))) FROM Items o",
           "SELECT EXISTS(SELECT 1 ORDER BY EXISTS("
           "SELECT 1 ORDER BY (SELECT sum(o.Id)))) FROM Items o",
           "SELECT EXISTS(SELECT 100 AS Id ORDER BY (SELECT sum(Id+o.Id))) FROM Items o",
           "SELECT EXISTS(SELECT 100 AS replay_consumer_alias_longer_than_small_storage "
           "ORDER BY (SELECT sum(replay_consumer_alias_longer_than_small_storage+o.Id))) "
           "FROM Items o",
           "SELECT EXISTS(SELECT 1 ORDER BY (SELECT group_concat(o.Name ORDER BY o.Id) "
           "FILTER(WHERE o.Id>1))) FROM Items o",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    ASSERT_EQ(2U, bound.query_count());
    const auto& outer = std::get<BoundSelectCore>(bound.query_cores()[0]);
    ASSERT_TRUE(outer.aggregate.has_value());
    ASSERT_EQ(1U, outer.aggregate->invocations.size());
    EXPECT_EQ(BoundQueryId{0},
              bound.aggregate_invocations()[outer.aggregate->invocations.front().value()].owner);
    EXPECT_TRUE(bound.root_query().captures.empty());
    const BoundQuery& consumer = bound.query(BoundQueryId{1});
    EXPECT_TRUE(consumer.order_by.empty());
    ASSERT_EQ(1U, consumer.captures.size());
    const auto* context = std::get_if<BoundAggregateContextCapture>(&consumer.captures.front());
    ASSERT_NE(nullptr, context);
    EXPECT_EQ(BoundQueryId{0}, context->query);
  }
}

TEST(Binder, ReplaysSurvivingAggregatesWithFreshQueryOwners) {
  const auto catalog = TestCatalog();
  const BoundSelect argument = BindOrThrow(
      "SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id+(SELECT o.Id)))) FROM Items o", catalog);
  ASSERT_EQ(3U, argument.query_count());
  EXPECT_EQ(std::optional{BoundQueryId{0}}, argument.query(BoundQueryId{2}).parent);
  EXPECT_TRUE(argument.root_query().captures.empty());

  const BoundSelect alias = BindOrThrow(
      "SELECT EXISTS(SELECT (SELECT 100) AS Id ORDER BY (SELECT sum(Id+o.Id))) FROM Items o",
      catalog);
  ASSERT_EQ(4U, alias.query_count());
  EXPECT_EQ(std::optional{BoundQueryId{1}}, alias.query(BoundQueryId{2}).parent);
  EXPECT_EQ(std::optional{BoundQueryId{0}}, alias.query(BoundQueryId{3}).parent);
  EXPECT_TRUE(alias.root_query().captures.empty());

  const BoundSelect multiple = BindOrThrow(
      "SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id)),(SELECT max(o.Id))) FROM Items o",
      catalog);
  ASSERT_EQ(2U, multiple.query_count());
  const auto& outer = std::get<BoundSelectCore>(multiple.query_cores()[0]);
  ASSERT_TRUE(outer.aggregate.has_value());
  EXPECT_EQ(2U, outer.aggregate->invocations.size());

  const BoundSelect local = BindOrThrow(
      "SELECT EXISTS(SELECT 1 FROM Items i ORDER BY (SELECT sum(i.Id+o.Id))) FROM Items o",
      catalog);
  ASSERT_EQ(2U, local.query_count());
  EXPECT_FALSE(std::get<BoundSelectCore>(local.query_cores()[0]).aggregate.has_value());
  EXPECT_TRUE(local.query(BoundQueryId{1}).order_by.empty());
}

TEST(Binder, PreservesDeferredAggregateReplayErrorsAndAliasBoundaries) {
  const auto catalog = TestCatalog();
  ExpectBindError("SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id+(SELECT 1,2)))) FROM Items o",
                  catalog, BindErrorCode::ColumnCountMismatch,
                  "sub-select returns 2 columns - expected 1");
  ExpectBindError(
      "SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id+((1 COLLATE missing)=2)))) FROM Items o",
      catalog, BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError(
      "SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id+0x10000000000000000))) FROM Items o",
      catalog, BindErrorCode::InvalidLiteral, "hex literal too big: 0x10000000000000000");
  ExpectBindError("SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id)),missing_order) FROM Items o",
                  catalog, BindErrorCode::NoSuchColumn, "no such column: missing_order");
  ExpectBindError(
      "SELECT EXISTS(SELECT 1 ORDER BY (SELECT 2 AS x ORDER BY sum(o.Id+x))) FROM Items o", catalog,
      BindErrorCode::UnsupportedFeature, "discarded outer aggregate aliases are not supported");
}

TEST(Binder, PublishesGlobalOrderingRetentionWithTheNativeSimpleCountException) {
  struct Case {
    std::string_view sql;
    std::size_t representatives;
  };
  const auto catalog = TestCatalog();
  for (const Case& test_case :
       {Case{"SELECT count(*) FROM Items o ORDER BY o.Name", 0},
        Case{"SELECT count() FROM Items o ORDER BY (SELECT o.Name)", 0},
        Case{"SELECT DISTINCT count(*) FROM Items o ORDER BY (SELECT o.Name)", 0},
        Case{"SELECT count(*) FROM sqlite_schema s ORDER BY (SELECT s.sql)", 0},
        Case{"SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY (SELECT o.Name)", 1},
        Case{"SELECT sum(o.id) FROM Items o ORDER BY (SELECT o.Name)", 1},
        Case{"SELECT count(*) FROM Items o ORDER BY sum(o.id),(SELECT o.Name)", 1},
        Case{"SELECT count(*) FILTER(WHERE 1) FROM Items o ORDER BY (SELECT o.Name)", 1},
        Case{"SELECT count(o.id) FROM Items o ORDER BY (SELECT o.Name)", 1},
        Case{"SELECT count(*) COLLATE BINARY FROM Items o ORDER BY (SELECT o.Name)", 1},
        Case{"SELECT +count(*) FROM Items o ORDER BY (SELECT o.Name)", 1},
        Case{"SELECT likely(count(*)) FROM Items o ORDER BY (SELECT o.Name)", 1}}) {
    SCOPED_TRACE(test_case.sql);
    const BoundSelect bound = BindOrThrow(test_case.sql, catalog);
    const auto& core = std::get<BoundSelectCore>(bound.query_cores()[0]);
    ASSERT_TRUE(core.aggregate.has_value());
    EXPECT_EQ(test_case.representatives, core.aggregate->representative_leaves.size());
  }
  constexpr std::string_view limited =
      "SELECT count(*) FROM Items o ORDER BY (SELECT o.Name),(SELECT o.Score)";
  ExpectBindError(limited, catalog, BindErrorCode::AggregateTermLimitExceeded,
                  "too many aggregate terms", BindEnvironment::Core(),
                  BindOptions{.maximum_aggregate_terms = 1});
  const BoundSelect accepted = BindOrThrow(limited, catalog, BindEnvironment::Core(),
                                           BindOptions{.maximum_aggregate_terms = 2});
  const auto& core = std::get<BoundSelectCore>(accepted.query_cores()[0]);
  ASSERT_TRUE(core.aggregate.has_value());
  EXPECT_TRUE(core.aggregate->representative_leaves.empty());
}

TEST(Binder, KeepsOnlyBindingCapturesForElidedGlobalOrdering) {
  struct Case {
    std::string_view sql;
    bool value;
  };
  const auto catalog = TestCatalog();
  for (const Case& test_case :
       {Case{"SELECT (SELECT count(*) FROM Items i ORDER BY o.Name) FROM Items o", false},
        Case{"SELECT (SELECT sum(i.id) FROM Items i ORDER BY o.Name) FROM Items o", false},
        Case{"SELECT (SELECT sum(i.id) FROM Items i GROUP BY i.id ORDER BY o.Name) "
             "FROM Items o",
             true}}) {
    SCOPED_TRACE(test_case.sql);
    const BoundSelect bound = BindOrThrow(test_case.sql, catalog);
    const BoundQuery& child = bound.query(BoundQueryId{1});
    ASSERT_EQ(1U, child.captures.size());
    const auto* capture = std::get_if<BoundSourceCapture>(&child.captures[0]);
    ASSERT_NE(nullptr, capture);
    EXPECT_EQ(BoundSourceId{0}, capture->identity.source);
    EXPECT_EQ(test_case.value, capture->value.has_value());
  }
}

TEST(Binder, CountsNestedResolutionAndNormalizedJoinHeightsTogether) {
  const auto catalog = TestCatalog();
  struct Case {
    std::string_view prefix;
    std::string_view suffix;
    std::size_t accepted_terms;
    bool joined = true;
  };
  const std::array cases{
      Case{.prefix = "SELECT (", .suffix = ")", .accepted_terms = 998},
      Case{.prefix = "SELECT 0+(", .suffix = ")", .accepted_terms = 997},
      Case{.prefix = "SELECT (SELECT (", .suffix = "))", .accepted_terms = 995},
      Case{.prefix = "SELECT (", .suffix = ")", .accepted_terms = 499, .joined = false},
  };
  for (const Case& test_case : cases) {
    for (const std::size_t extra : {0U, 1U}) {
      SCOPED_TRACE(::testing::Message{} << test_case.prefix << '/' << test_case.joined << '/'
                                        << extra);
      std::string sql{test_case.prefix};
      sql.append(test_case.joined ? "SELECT 1 FROM Items a JOIN Items b ON " : "SELECT 1 WHERE ");
      sql.append("1");
      for (std::size_t term = 1; term < test_case.accepted_terms + extra; ++term) {
        sql.append(" AND 1");
      }
      sql.append(test_case.suffix);
      const auto bound = BindSelectStatement(ParseTree(sql), catalog);
      if (extra == 0U) {
        ASSERT_TRUE(bound.has_value()) << bound.error().detail;
      } else {
        ASSERT_FALSE(bound.has_value());
        EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, bound.error().code);
      }
    }
  }
}

TEST(Binder, AppliesThePinnedCumulativeNestedSelectResolutionLimit) {
  std::string sql = "SELECT 7";
  for (std::size_t depth = 0; depth < 44U; ++depth) {
    sql = "SELECT (" + sql + ")";
  }
  const auto bound = BindSelectStatement(ParseTree(sql), TestCatalog());
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, bound.error().code);
}

TEST(Binder, AppliesThePinnedCorrelatedSourceResolutionHeightBoundary) {
  for (const std::size_t depth : {42U, 43U}) {
    SCOPED_TRACE(depth);
    std::string expression = "o.id";
    for (std::size_t index = 0; index < depth; ++index) {
      expression = "(SELECT " + expression + ")";
    }
    const auto bound =
        BindSelectStatement(ParseTree("SELECT " + expression + " FROM Items o"), TestCatalog());
    if (depth == 42U) {
      ASSERT_TRUE(bound.has_value()) << bound.error().detail;
    } else {
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, bound.error().code);
    }
  }
}

TEST(Binder, ExpandsWildcardsAndPublishesDirectColumnMetadata) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  BoundSelect select =
      BindOrThrow("SELECT *, q._rowid_ AS hidden, (q.Name) AS n, q.rowid FROM Items AS q", catalog);

  ASSERT_TRUE(select.valid());
  EXPECT_EQ("SELECT *, q._rowid_ AS hidden, (q.Name) AS n, q.rowid FROM Items AS q",
            select.source().bytes());
  ASSERT_EQ(catalog.get(), select.catalog());
  ASSERT_EQ(1U, select.table_sources().size());
  EXPECT_EQ(BoundSourceKind::CatalogTable, select.table_sources().front().kind);
  EXPECT_EQ(TableId{0}, select.table_sources().front().table);

  ASSERT_EQ(5U, select.source_columns().size());
  EXPECT_EQ("Name", select.source_columns()[1].name);
  EXPECT_EQ(TypeAffinity::Text, select.source_columns()[1].affinity);
  EXPECT_EQ("NOCASE", select.source_columns()[1].collation_name);

  ASSERT_EQ(8U, select.result_columns().size());
  EXPECT_EQ("id", select.result_columns()[0].name);
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, select.result_columns()[0].declared_type);
  EXPECT_EQ("Name", select.result_columns()[1].name);
  EXPECT_EQ("Score", select.result_columns()[2].name);
  EXPECT_EQ("rowid", select.result_columns()[3].name);
  EXPECT_EQ("TRUE", select.result_columns()[4].name);

  EXPECT_EQ("hidden", select.result_columns()[5].name);
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, select.result_columns()[5].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, select.result_columns()[5].affinity);
  EXPECT_TRUE(std::holds_alternative<BoundRowIdExpression>(ResultExpression(select, 5).payload));

  EXPECT_EQ("n", select.result_columns()[6].name);
  EXPECT_EQ(std::optional<std::string>{"TEXT"}, select.result_columns()[6].declared_type);
  const auto& parenthesized_column =
      std::get<BoundColumnExpression>(ResultExpression(select, 6).payload);
  EXPECT_EQ(BoundSourceColumnId{1}, parenthesized_column.column);

  EXPECT_EQ("rowid", select.result_columns()[7].name);
  EXPECT_EQ(std::optional<std::string>{"TEXT"}, select.result_columns()[7].declared_type);
  const auto& declared_rowid = std::get<BoundColumnExpression>(ResultExpression(select, 7).payload);
  EXPECT_EQ(BoundSourceColumnId{3}, declared_rowid.column);

  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  const BoundSelect moved = std::move(select);
  EXPECT_FALSE(select.valid());
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_TRUE(moved.valid());
}

TEST(Binder, PublishesIntegerPrimaryKeyMetadataForHiddenRowIdNames) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BoundSelect aliased = BindOrThrow("SELECT _rowid_, oid FROM Items", catalog);
  ASSERT_EQ(2U, aliased.result_columns().size());
  for (const BoundResultColumn& result : aliased.result_columns()) {
    EXPECT_EQ("id", result.name);
    EXPECT_EQ(std::optional<std::string>{"INTEGER"}, result.declared_type);
    EXPECT_EQ(TypeAffinity::Integer, result.affinity);
  }

  const BoundSelect ordinary =
      BindOrThrow("SELECT rowid, _rowid_, oid FROM CustomCollation", catalog);
  ASSERT_EQ(3U, ordinary.result_columns().size());
  for (const BoundResultColumn& result : ordinary.result_columns()) {
    EXPECT_EQ("rowid", result.name);
    EXPECT_EQ(std::optional<std::string>{"INTEGER"}, result.declared_type);
    EXPECT_EQ(TypeAffinity::Integer, result.affinity);
  }
}

TEST(Binder, PublishesDistinctOccurrenceOwnersAcrossCompoundSourceScopes) {
  const BoundSelect select = BindOrThrow(
      "SELECT a.id,a._rowid_ FROM Items AS a "
      "UNION ALL VALUES(0,0) "
      "UNION ALL SELECT b.id,b._rowid_ FROM Items AS b",
      TestCatalog());
  const std::span<const BoundQueryCore> cores = select.query_cores();
  ASSERT_EQ(3U, cores.size());
  ASSERT_NE(nullptr, cores.data());
  const auto* left = std::get_if<BoundSelectCore>(&cores[0]);
  ASSERT_NE(nullptr, left);
  const auto* right = std::get_if<BoundSelectCore>(&cores[2]);
  ASSERT_NE(nullptr, right);
  ASSERT_EQ(1U, left->table_sources.size());
  ASSERT_EQ(1U, right->table_sources.size());
  EXPECT_EQ(left->table_sources.front().table, right->table_sources.front().table);
  EXPECT_EQ(BoundSourceId{0}, left->table_sources.front().id);
  EXPECT_EQ(BoundSourceId{1}, right->table_sources.front().id);
  EXPECT_NE(left->table_sources.front().id, right->table_sources.front().id);
  for (const BoundSelectCore* core : std::array{left, right}) {
    const auto source_columns =
        select.source_columns().subspan(core->source_column_begin, core->source_column_count);
    ASSERT_EQ(5U, source_columns.size());
    for (const BoundSourceColumn& column : source_columns) {
      EXPECT_EQ(core->table_sources.front().id, column.source);
    }
    EXPECT_TRUE(source_columns[0].rowid_alias);
    EXPECT_FALSE(source_columns[3].rowid_alias);
    const auto* rowid = std::get_if<BoundRowIdExpression>(
        &select.expression(core->result_columns[1].expression).payload);
    ASSERT_NE(nullptr, rowid);
    EXPECT_EQ(core->table_sources.front().id, rowid->source);
  }
}

TEST(Binder, NormalizesOwnedRowIdAliasesThroughOneSourceLeafContract) {
  const BoundSelect select = BindOrThrow(
      "SELECT id,_rowid_,rowid,Name FROM Items "
      "UNION ALL SELECT id,_rowid_,rowid,Name FROM Items",
      TestCatalog());
  std::array<BoundSourceLeafIdentity, 2> rowids;
  for (std::size_t index = 0; index < rowids.size(); ++index) {
    const auto& core = std::get<BoundSelectCore>(select.query_cores()[index]);
    const auto identity = [&](std::size_t result) {
      return RequiredOptional(BoundSourceLeafIdentityOf(
          select.expression(core.result_columns[result].expression), select.source_columns()));
    };
    rowids[index] = identity(1);
    EXPECT_EQ(identity(0), rowids[index]);
    EXPECT_TRUE(rowids[index].is_rowid());
    EXPECT_EQ(core.table_sources.front().id, rowids[index].source);
    const BoundSourceLeafIdentity declared_rowid = identity(2);
    EXPECT_FALSE(declared_rowid.is_rowid());
    EXPECT_EQ(BoundSourceColumnId{static_cast<std::uint32_t>(core.source_column_begin + 3U)},
              declared_rowid.column);
    EXPECT_NE(rowids[index], declared_rowid);
    EXPECT_EQ(core.table_sources.front().id, identity(3).source);
  }
  EXPECT_NE(rowids[0], rowids[1]);

  const BoundSelect constant = BindOrThrow("SELECT 1", TestCatalog());
  EXPECT_FALSE(BoundSourceLeafIdentityOf(ResultExpression(constant, 0), constant.source_columns())
                   .has_value());
}

TEST(Binder, AllocatesOnlyRealOccurrencesAndSeparatesSchemaSources) {
  const BoundSelect select = BindOrThrow(
      "SELECT 0,'zero' UNION ALL VALUES(1,'one') "
      "UNION ALL SELECT rowid,name FROM sqlite_schema "
      "UNION ALL SELECT _rowid_,Name FROM Items",
      TestCatalog());
  ASSERT_EQ(4U, select.query_cores().size());
  EXPECT_TRUE(std::get<BoundSelectCore>(select.query_cores()[0]).table_sources.empty());
  EXPECT_TRUE(std::holds_alternative<BoundValuesCore>(select.query_cores()[1]));
  for (std::size_t index = 2; index < select.query_cores().size(); ++index) {
    const auto& core = std::get<BoundSelectCore>(select.query_cores()[index]);
    ASSERT_EQ(1U, core.table_sources.size());
    EXPECT_EQ(BoundSourceId{static_cast<std::uint32_t>(index - 2U)}, core.table_sources.front().id);
    const auto* rowid = std::get_if<BoundRowIdExpression>(
        &select.expression(core.result_columns[0].expression).payload);
    ASSERT_NE(nullptr, rowid);
    EXPECT_EQ(core.table_sources.front().id, rowid->source);
    for (const BoundSourceColumn& column :
         select.source_columns().subspan(core.source_column_begin, core.source_column_count)) {
      EXPECT_EQ(core.table_sources.front().id, column.source);
      if (core.table_sources.front().kind == BoundSourceKind::SchemaTable) {
        EXPECT_FALSE(column.rowid_alias);
        EXPECT_FALSE(column.catalog_column.has_value());
      }
    }
  }
}

TEST(StatementBinder, PreservesSingleTargetSourceOwnershipAndRowIdFacts) {
  const std::array queries{
      "INSERT INTO Items(id) VALUES(1)",
      "UPDATE Items SET Score=Score+1 WHERE _rowid_=?1",
      "DELETE FROM Items WHERE oid=?1",
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    const BoundStatement statement = BindStatementOrThrow(sql, MutationCatalog());
    std::visit(
        [&](const auto& bound) {
          using Bound = std::decay_t<decltype(bound)>;
          if constexpr (std::is_same_v<Bound, BoundUpdate> || std::is_same_v<Bound, BoundDelete>) {
            ASSERT_FALSE(bound.source_columns().empty());
            for (const BoundSourceColumn& column : bound.source_columns()) {
              EXPECT_EQ(BoundSourceId{0}, column.source);
              EXPECT_EQ(column.catalog_column == bound.target().rowid_alias, column.rowid_alias);
            }
            for (const BoundExpression& expression : bound.expressions()) {
              if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expression.payload);
                  rowid != nullptr) {
                EXPECT_EQ(BoundSourceId{0}, rowid->source);
              }
            }
          } else if constexpr (std::is_same_v<Bound, BoundInsert>) {
            for (const BoundExpression& expression : bound.expressions()) {
              EXPECT_FALSE(BoundSourceLeafIdentityOf(expression, {}).has_value());
            }
          } else {
            ADD_FAILURE() << "expected a single-target mutation";
          }
        },
        statement);
  }
}

TEST(Binder, RejectsInvalidTrustedColumnIdsInsteadOfHidingThemAsNonLeaves) {
  const BoundSelect select = BindOrThrow("SELECT id FROM Items", TestCatalog());
  const BoundExpression invalid{
      .payload =
          BoundColumnExpression{
              .column =
                  BoundSourceColumnId{static_cast<std::uint32_t>(select.source_columns().size())},
          },
  };
  constexpr int kInvariantTermination = 73;
  EXPECT_EXIT(
      {
        std::set_terminate([] { std::_Exit(kInvariantTermination); });
        static_cast<void>(BoundSourceLeafIdentityOf(invalid, select.source_columns()));
      },
      ::testing::ExitedWithCode(kInvariantTermination), "");
}

TEST(Binder, ResolvesJoinedAliasesActualMatchesAndWildcardOrder) {
  const BoundSelect select =
      BindOrThrow("SELECT q.id,q.key,q.* FROM Items AS q CROSS JOIN wr AS q", TestCatalog());
  ASSERT_EQ(2U, select.table_sources().size());
  ASSERT_EQ(8U, select.result_columns().size());
  EXPECT_EQ("id", select.result_columns()[2].name);
  EXPECT_EQ("Name", select.result_columns()[3].name);
  EXPECT_EQ("key", select.result_columns()[7].name);
  const auto identity = [&](std::size_t result) {
    return RequiredOptional(
        BoundSourceLeafIdentityOf(ResultExpression(select, result), select.source_columns()));
  };
  EXPECT_EQ(BoundSourceId{0}, identity(0).source);
  EXPECT_EQ(BoundSourceId{1}, identity(1).source);
  EXPECT_EQ(SourceJoinKind::Cross, select.table_sources()[1].join);
  EXPECT_EQ(5U, select.table_sources()[1].source_column_begin);
  EXPECT_EQ(1U, select.table_sources()[1].source_column_count);

  const BoundSelect hidden = BindOrThrow("SELECT q.oid FROM wr AS q,Items AS q", TestCatalog());
  const auto* rowid = std::get_if<BoundRowIdExpression>(&ResultExpression(hidden, 0).payload);
  ASSERT_NE(nullptr, rowid);
  EXPECT_EQ(BoundSourceId{1}, rowid->source);
}

TEST(Binder, RejectsJoinedAmbiguityBeforeAliasBooleanOrDqsFallback) {
  const std::array queries{
      "SELECT id FROM Items a,Items b",
      "SELECT a.id FROM Items a,Items a",
      "SELECT oid FROM Items a,Items b",
      "SELECT \"id\" FROM Items a,Items b",
      "SELECT a.Name AS id FROM Items a,Items b WHERE id>0",
      "SELECT TRUE FROM Items a,Items b",
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    const auto bound = BindSelectStatement(ParseTree(sql), TestCatalog());
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(BindErrorCode::AmbiguousColumn, bound.error().code);
    EXPECT_TRUE(bound.error().detail.starts_with("ambiguous column name: "));
  }
  const BoundSelect fallback =
      BindOrThrow("SELECT \"missing\" FROM Items a,Items b", TestCatalog());
  EXPECT_EQ("missing", std::get<BoundLiteralExpression>(ResultExpression(fallback, 0).payload)
                           .value.text_value()
                           ->bytes());
  const auto aggregate = BindSelectStatement(
      ParseTree("SELECT count() FROM Items a CROSS JOIN Items b"), TestCatalog());
  ASSERT_TRUE(aggregate.has_value());
  const auto& core = std::get<BoundSelectCore>(aggregate->query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  EXPECT_EQ(2U, core.table_sources.size());
  EXPECT_EQ(1U, core.aggregate->invocations.size());
}

TEST(Binder, ResolvesGeneratedWildcardColumnsAndRejectsDuplicateQualifierAmbiguity) {
  const std::array queries{
      "SELECT q.* FROM Items q,Items q",
      "SELECT * FROM Items,Items",
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    const auto rejected = BindSelectStatement(ParseTree(sql), TestCatalog());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::AmbiguousColumn, rejected.error().code);
    EXPECT_TRUE(rejected.error().detail.starts_with("ambiguous column name: main."));
    EXPECT_TRUE(rejected.error().detail.ends_with(".id"));
  }
}

TEST(Binder, BindsOnAliasesAndInnerForwardSourcesButRejectsLeftForwardScope) {
  const auto catalog = TestCatalog();
  const BoundSelect aliased =
      BindOrThrow("SELECT a.id AS key FROM Items a LEFT JOIN Items b ON key=b.id", catalog);
  ASSERT_EQ(2U, aliased.table_sources().size());
  EXPECT_TRUE(aliased.table_sources()[1].on.has_value());
  const BoundSelect forward = BindOrThrow(
      "SELECT a.id FROM Items a JOIN Items b ON c.id=b.id JOIN Items c ON c.id=a.id", catalog);
  EXPECT_EQ(3U, forward.table_sources().size());
  const auto invalid = BindSelectStatement(
      ParseTree(
          "SELECT a.id FROM Items a LEFT JOIN Items b ON c.id=b.id JOIN Items c ON c.id=a.id"),
      catalog);
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(BindErrorCode::JoinConditionScope, invalid.error().code);
  EXPECT_EQ("ON clause references tables to its right", invalid.error().detail);
  const auto first = BindSelectStatement(ParseTree("SELECT id FROM Items ON id=1"), catalog);
  ASSERT_FALSE(first.has_value());
  EXPECT_EQ(BindErrorCode::JoinConditionScope, first.error().code);
  EXPECT_EQ("a JOIN clause is required before ON", first.error().detail);
  const auto aggregate = BindSelectStatement(
      ParseTree("SELECT count() FROM Items a JOIN Items b ON count()>0"), catalog);
  ASSERT_FALSE(aggregate.has_value());
  EXPECT_EQ(BindErrorCode::AggregateMisuse, aggregate.error().code);
}

TEST(Binder, ChecksOnlyNativeMarkedOnRegionsIncludingCapturedSources) {
  const auto catalog = TestCatalog();
  for (const std::string_view definition : {"c.id", "(SELECT c.id)"}) {
    const std::string sql = "SELECT " + std::string{definition} +
                            " AS later FROM Items a LEFT JOIN Items b ON later "
                            "CROSS JOIN Items c";
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    const auto sources = bound.table_sources();
    ASSERT_EQ(3U, sources.size());
    ASSERT_TRUE(sources[1].on.has_value());
    EXPECT_FALSE(bound.expression(*sources[1].on).properties.on_origin.has_value());
  }
  const BoundSelect right = BindOrThrow(
      "SELECT c.id AS later FROM Items a JOIN Items b ON later "
      "RIGHT JOIN Items c ON 1",
      catalog);
  EXPECT_EQ(3U, right.table_sources().size());
  for (const std::string_view condition :
       {"+later", "later COLLATE BINARY", "likely(later)", "abs(later)", "(SELECT c.id)"}) {
    const std::string sql = "SELECT c.id AS later FROM Items a LEFT JOIN Items b ON " +
                            std::string{condition} + " CROSS JOIN Items c";
    SCOPED_TRACE(sql);
    const auto rejected = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::JoinConditionScope, rejected.error().code);
    EXPECT_EQ("ON clause references tables to its right", rejected.error().detail);
  }
}

TEST(Binder, ChecksNativeOnAliasRegionsAtThePinnedDepthBoundary) {
  const auto catalog = TestCatalog();
  for (const std::size_t height : {999U, 1000U}) {
    SCOPED_TRACE(height);
    std::string expression = "c.id";
    for (std::size_t index = 1; index < height; ++index) {
      expression += "+0";
    }
    const std::string sql = "SELECT " + expression +
                            " AS later FROM Items a LEFT JOIN Items b ON later "
                            "CROSS JOIN Items c LIMIT 0";
    auto parsed = ParseOne(Utf8View{sql});
    if (!parsed.has_value()) {
      EXPECT_EQ(1000U, height);
      EXPECT_EQ(ParseErrorCode::ExpressionDepthExceeded, parsed.error().code);
      continue;
    }
    ASSERT_TRUE(parsed->tree.has_value());
    const auto bound = BindSelectStatement(std::move(*parsed->tree), catalog);
    if (height == 999U) {
      ASSERT_TRUE(bound.has_value()) << bound.error().detail;
      ASSERT_EQ(3U, bound->table_sources().size());
      ASSERT_TRUE(bound->table_sources()[1].on.has_value());
      EXPECT_FALSE(
          bound->expression(*bound->table_sources()[1].on).properties.on_origin.has_value());
    } else {
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, bound.error().code);
    }
  }
}

TEST(Binder, PublishesMergedColumnProvenanceWithoutChangingPhysicalOwnership) {
  const BoundSelect select =
      BindOrThrow("SELECT id,a.id,b.id FROM Items a LEFT JOIN Items b USING(id,id)", TestCatalog());
  const auto sources = select.table_sources();
  ASSERT_EQ(2U, sources.size());
  const auto right =
      BoundSourceColumnId{static_cast<std::uint32_t>(sources[1].source_column_begin)};
  EXPECT_FALSE(select.source_columns()[0].merged_into.has_value());
  EXPECT_EQ(BoundSourceColumnId{0}, select.source_columns()[right.value()].merged_into);
  EXPECT_EQ(sources[1].id, select.source_columns()[right.value()].source);
  ASSERT_TRUE(sources[1].on.has_value());
  EXPECT_TRUE(
      std::holds_alternative<BoundBinaryExpression>(select.expression(*sources[1].on).payload));
  EXPECT_EQ(BoundSourceColumnId{0},
            std::get<BoundColumnExpression>(ResultExpression(select, 0).payload).column);
  EXPECT_EQ(BoundSourceColumnId{0},
            std::get<BoundColumnExpression>(ResultExpression(select, 1).payload).column);
  EXPECT_EQ(right, std::get<BoundColumnExpression>(ResultExpression(select, 2).payload).column);
  const BoundSelect collated =
      BindOrThrow("SELECT Name FROM Items a JOIN Items b USING(Name)", TestCatalog());
  const auto& comparison = std::get<BoundComparisonExpression>(
      collated.expression(*collated.table_sources()[1].on).payload);
  EXPECT_EQ(TypeAffinity::Blob, comparison.affinity);
  EXPECT_EQ("NOCASE", collated.collations()[comparison.collation.value()].name);
}

TEST(Binder, ResolvesMergedDuplicateQualifiersThroughTheCanonicalWildcardResolver) {
  const auto catalog = TestCatalog();
  const BoundSelect natural =
      BindOrThrow("SELECT q.* FROM Items q NATURAL LEFT JOIN Items q", catalog);
  const std::size_t columns = natural.table_sources()[0].source_column_count;
  ASSERT_EQ(columns * 2U, natural.result_columns().size());
  for (std::size_t index = 0; index < natural.result_columns().size(); ++index) {
    EXPECT_EQ(BoundSourceColumnId{static_cast<std::uint32_t>(index % columns)},
              std::get<BoundColumnExpression>(ResultExpression(natural, index).payload).column);
  }
  const BoundSelect qualified =
      BindOrThrow("SELECT q.id FROM Items q JOIN Items q USING(id)", catalog);
  EXPECT_EQ(BoundSourceColumnId{0},
            std::get<BoundColumnExpression>(ResultExpression(qualified, 0).payload).column);
  const auto unrelated =
      BindSelectStatement(ParseTree("SELECT * FROM Items q JOIN Items q USING(id)"), catalog);
  ASSERT_FALSE(unrelated.has_value());
  EXPECT_EQ(BindErrorCode::AmbiguousColumn, unrelated.error().code);
  const auto rowid =
      BindSelectStatement(ParseTree("SELECT q.rowid FROM Items q JOIN Items q USING(id)"), catalog);
  ASSERT_FALSE(rowid.has_value());
  EXPECT_EQ(BindErrorCode::AmbiguousColumn, rowid.error().code);
}

TEST(Binder, UsesFirstVisibleLeftUsingColumnAndRejectsMissingOrIllegalClauses) {
  const auto catalog = TestCatalog();
  const BoundSelect prefix =
      BindOrThrow("SELECT a.id,b.id,c.id FROM Items a,Items b JOIN Items c USING(id)", catalog);
  const auto sources = prefix.table_sources();
  ASSERT_EQ(3U, sources.size());
  const auto third_begin = sources[2].source_column_begin;
  EXPECT_EQ(BoundSourceColumnId{0}, prefix.source_columns()[third_begin].merged_into);
  EXPECT_FALSE(prefix.source_columns()[sources[1].source_column_begin].merged_into.has_value());
  const auto ambiguous = BindSelectStatement(
      ParseTree("SELECT id FROM Items a,Items b JOIN Items c USING(id)"), catalog);
  ASSERT_FALSE(ambiguous.has_value());
  EXPECT_EQ(BindErrorCode::AmbiguousColumn, ambiguous.error().code);
  struct Case {
    std::string_view sql;
    std::string_view detail;
  };
  const std::array cases{
      Case{.sql = "SELECT * FROM Items USING(id)",
           .detail = "a JOIN clause is required before USING"},
      Case{.sql = "SELECT * FROM Items a JOIN Items b USING(_rowid_)",
           .detail = "cannot join using column _rowid_ - column not present in both tables"},
      Case{.sql = "SELECT * FROM Items a JOIN Items b USING(absent)",
           .detail = "cannot join using column absent - column not present in both tables"},
      Case{.sql = "SELECT * FROM Items a NATURAL JOIN Items b ON 1",
           .detail = "a NATURAL join may not have an ON or USING clause"},
      Case{.sql = "SELECT * FROM Items a NATURAL JOIN Items b USING(id)",
           .detail = "a NATURAL join may not have an ON or USING clause"},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto rejected = BindSelectStatement(ParseTree(test_case.sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::JoinConditionScope, rejected.error().code);
    EXPECT_EQ(test_case.detail, rejected.error().detail);
  }
  const BoundSelect explicit_rowid =
      BindOrThrow("SELECT rowid FROM Items a JOIN Items b USING(rowid)", catalog);
  EXPECT_EQ(BoundSourceColumnId{3},
            std::get<BoundColumnExpression>(ResultExpression(explicit_rowid, 0).payload).column);
}

TEST(Binder, ResolvesPreservedWildcardKeysWithoutChangingExplicitPhysicalReferences) {
  const auto catalog = TestCatalog();
  const std::size_t columns = catalog->table(TableId{0}).columns.size();
  for (const bool full : {false, true}) {
    SCOPED_TRACE(full);
    const BoundSelect select =
        BindOrThrow("SELECT a.*,a.id,b.id FROM Items a " +
                        std::string{full ? "FULL JOIN" : "RIGHT JOIN"} + " Items b USING(id)",
                    catalog);
    ASSERT_EQ(columns + 2U, select.result_columns().size());
    const BoundSourceColumnId right{
        static_cast<std::uint32_t>(select.table_sources()[1].source_column_begin)};
    const auto* reference =
        std::get_if<BoundAliasReferenceExpression>(&ResultExpression(select, 0).payload);
    ASSERT_NE(nullptr, reference);
    const BoundExpression& value = select.expression(reference->target);
    if (full) {
      const auto* coalesce = std::get_if<BoundCoalesceExpression>(&value.payload);
      ASSERT_NE(nullptr, coalesce);
      EXPECT_EQ(2U, coalesce->arguments.size());
      EXPECT_EQ(std::nullopt, select.result_columns()[0].declared_type);
    } else {
      EXPECT_EQ(right, std::get<BoundColumnExpression>(value.payload).column);
      EXPECT_EQ("INTEGER", select.result_columns()[0].declared_type);
    }
    EXPECT_EQ("id", select.result_columns()[0].name);
    EXPECT_EQ(BoundSourceColumnId{0},
              std::get<BoundColumnExpression>(ResultExpression(select, columns).payload).column);
    EXPECT_EQ(
        right,
        std::get<BoundColumnExpression>(ResultExpression(select, columns + 1U).payload).column);
  }
}

TEST(Binder, PublishesRightMergedValuesWithoutChangingUniquePhysicalQualifiers) {
  const BoundSelect bound =
      BindOrThrow("SELECT id,a.id,b.id FROM Items a RIGHT JOIN Items b USING(id)", TestCatalog());
  const auto right_begin = bound.table_sources()[1].source_column_begin;
  ASSERT_TRUE(bound.source_columns()[0].joined_value.has_value());
  const auto& merged = std::get<BoundAliasReferenceExpression>(ResultExpression(bound, 0).payload);
  EXPECT_EQ(BoundSourceColumnId{static_cast<std::uint32_t>(right_begin)},
            std::get<BoundColumnExpression>(bound.expression(merged.target).payload).column);
  EXPECT_EQ(BoundSourceColumnId{0},
            std::get<BoundColumnExpression>(ResultExpression(bound, 1).payload).column);
  EXPECT_EQ(BoundSourceColumnId{static_cast<std::uint32_t>(right_begin)},
            std::get<BoundColumnExpression>(ResultExpression(bound, 2).payload).column);
  EXPECT_EQ("INTEGER", bound.result_columns()[0].declared_type);
  const BoundSelect duplicate =
      BindOrThrow("SELECT q.id FROM Items q RIGHT JOIN Items q USING(id)", TestCatalog());
  EXPECT_EQ(BoundSourceColumnId{static_cast<std::uint32_t>(right_begin)},
            std::get<BoundColumnExpression>(ResultExpression(duplicate, 0).payload).column);
}

TEST(Binder, PublishesFullMergedCoalescesWithScopedProvenanceAndDeferredProperties) {
  const auto catalog = TestCatalog();
  const BoundSelect bound =
      BindOrThrow("SELECT id,a.id,b.id FROM Items a FULL JOIN Items b USING(id)", catalog);
  const auto& merged = std::get<BoundAliasReferenceExpression>(ResultExpression(bound, 0).payload);
  const BoundExpression& value = bound.expression(merged.target);
  EXPECT_TRUE(std::holds_alternative<BoundCoalesceExpression>(value.payload));
  EXPECT_EQ(TypeAffinity::Integer, value.properties.affinity);
  EXPECT_EQ(std::nullopt, bound.result_columns()[0].declared_type);
  EXPECT_EQ(BoundSourceColumnId{0},
            std::get<BoundColumnExpression>(ResultExpression(bound, 1).payload).column);
  EXPECT_EQ(BoundSourceColumnId{5},
            std::get<BoundColumnExpression>(ResultExpression(bound, 2).payload).column);
  const BoundSelect subgroup = BindOrThrow(
      "SELECT q.id,c.id FROM Items q FULL JOIN Items q USING(id) FULL JOIN Items c USING(id)",
      catalog);
  const auto& scoped = std::get<BoundCoalesceExpression>(ResultExpression(subgroup, 0).payload);
  ASSERT_EQ(2U, scoped.arguments.size());
  EXPECT_EQ("q.id", subgroup.result_columns()[0].name);
  EXPECT_EQ(std::nullopt, subgroup.result_columns()[0].declared_type);
  EXPECT_EQ(BoundSourceColumnId{10},
            std::get<BoundColumnExpression>(ResultExpression(subgroup, 1).payload).column);
  const BoundSelect replaced = BindOrThrow(
      "SELECT q.id FROM Items q FULL JOIN Items q USING(id) RIGHT JOIN Items q USING(id)", catalog);
  EXPECT_EQ(BoundSourceColumnId{10},
            std::get<BoundColumnExpression>(ResultExpression(replaced, 0).payload).column);
  EXPECT_EQ("INTEGER", replaced.result_columns()[0].declared_type);
}

TEST(Binder, RejectsForwardOnThroughoutRightCoresWithoutAffectingOtherArms) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT a.id FROM Items a JOIN Items b ON c.id=b.id "
           "JOIN Items c ON a.id=c.id RIGHT JOIN Items d ON d.id=a.id",
           "SELECT a.id FROM Items a RIGHT JOIN Items b ON a.id=b.id "
           "JOIN Items c ON d.id=c.id JOIN Items d ON d.id=b.id",
       }) {
    const auto rejected = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::JoinConditionScope, rejected.error().code);
    EXPECT_EQ("ON clause references tables to its right", rejected.error().detail);
  }
  const auto independent = BindOrThrow(
      "SELECT a.id FROM Items a JOIN Items b ON c.id=b.id JOIN Items c ON c.id=a.id "
      "UNION ALL SELECT a.id FROM Items a RIGHT JOIN Items b ON a.id=b.id",
      catalog);
  EXPECT_EQ(2U, independent.query_cores().size());
}

TEST(Binder, NormalizesRightUsingPredicatesFromAllPriorPhysicalContributors) {
  const auto catalog = TestCatalog();
  const BoundSelect bound = BindOrThrow(
      "SELECT a.id FROM Items a LEFT JOIN Items b USING(id) RIGHT JOIN Items c USING(id)", catalog);
  const auto on = bound.table_sources()[2].on;
  ASSERT_TRUE(on.has_value());
  const auto& equality = std::get<BoundComparisonExpression>(bound.expression(*on).payload);
  const auto* coalesce =
      std::get_if<BoundCoalesceExpression>(&bound.expression(equality.left).payload);
  ASSERT_NE(nullptr, coalesce);
  ASSERT_EQ(2U, coalesce->arguments.size());
  EXPECT_EQ(
      BoundSourceColumnId{0},
      std::get<BoundColumnExpression>(bound.expression(coalesce->arguments[0]).payload).column);
  EXPECT_EQ(
      BoundSourceColumnId{5},
      std::get<BoundColumnExpression>(bound.expression(coalesce->arguments[1]).payload).column);
  const auto ambiguous = BindSelectStatement(
      ParseTree("SELECT a.id FROM Items a,Items b RIGHT JOIN Items c USING(id)"), catalog);
  ASSERT_FALSE(ambiguous.has_value());
  EXPECT_EQ(BindErrorCode::JoinConditionScope, ambiguous.error().code);
  EXPECT_EQ("ambiguous reference to id in USING()", ambiguous.error().detail);
}

TEST(Binder, EnforcesCombinedGeneratedJoinHeightAcrossSourcesAndWhere) {
  struct Case {
    std::size_t sources;
    std::size_t names;
    std::string_view where;
    bool accepted;
    std::string_view leading_on{};
    std::string_view trailing_on{};
  };
  const std::array cases{
      Case{.sources = 2, .names = 999, .where = "", .accepted = true},
      Case{.sources = 2, .names = 1000, .where = "", .accepted = false},
      Case{.sources = 3, .names = 499, .where = "", .accepted = true},
      Case{.sources = 3, .names = 500, .where = "", .accepted = false},
      Case{.sources = 2, .names = 998, .where = " WHERE 0", .accepted = true},
      Case{.sources = 2, .names = 999, .where = " WHERE 0", .accepted = false},
      Case{.sources = 2, .names = 997, .where = " WHERE t0.id>0", .accepted = true},
      Case{.sources = 2, .names = 998, .where = " WHERE t0.id>0", .accepted = false},
      Case{.sources = 2, .names = 998, .where = " WHERE id COLLATE BINARY>0", .accepted = true},
      Case{.sources = 2, .names = 999, .where = " WHERE id COLLATE BINARY>0", .accepted = false},
      Case{.sources = 10, .names = 111, .where = "", .accepted = true},
      Case{.sources = 64, .names = 16, .where = "", .accepted = false},
      Case{.sources = 2,
           .names = 997,
           .where = "",
           .accepted = true,
           .leading_on = " JOIN Items extra ON t0.id=extra.id"},
      Case{.sources = 2,
           .names = 998,
           .where = "",
           .accepted = false,
           .leading_on = " JOIN Items extra ON t0.id=extra.id"},
      Case{.sources = 2,
           .names = 998,
           .where = "",
           .accepted = true,
           .trailing_on = " JOIN Items extra ON t0.id=extra.id"},
      Case{.sources = 2,
           .names = 999,
           .where = "",
           .accepted = false,
           .trailing_on = " JOIN Items extra ON t0.id=extra.id"},
      Case{.sources = 2,
           .names = 998,
           .where = "",
           .accepted = false,
           .leading_on = " RIGHT JOIN Items extra USING(id)"},
  };
  const auto catalog = TestCatalog();
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sources);
    SCOPED_TRACE(test_case.names);
    SCOPED_TRACE(test_case.where);
    SCOPED_TRACE(test_case.leading_on);
    SCOPED_TRACE(test_case.trailing_on);
    std::string sql = "SELECT count() FROM Items t0";
    sql += test_case.leading_on;
    for (std::size_t source = 1; source < test_case.sources; ++source) {
      sql += " JOIN Items t" + std::to_string(source) + " USING(";
      for (std::size_t name = 0; name < test_case.names; ++name) {
        sql += name == 0U ? "id" : ",id";
      }
      sql += ')';
    }
    sql += test_case.trailing_on;
    sql += test_case.where;
    const auto bound = BindSelectStatement(ParseTree(sql), catalog);
    if (test_case.accepted) {
      ASSERT_TRUE(bound.has_value()) << bound.error().detail;
    } else {
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, bound.error().code);
      EXPECT_EQ(ErrorCode::Generic, bound.error().base_error_code());
      EXPECT_EQ("Expression tree is too large (maximum depth 1000)", bound.error().detail);
    }
  }
}

TEST(Binder, BindsSyntheticSchemaTableAndLegacyWildcardQualifier) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select =
      BindOrThrow("SELECT sqlite_master.*, rowid FROM main.sqlite_schema", catalog);

  ASSERT_EQ(1U, select.table_sources().size());
  EXPECT_EQ(BoundSourceKind::SchemaTable, select.table_sources().front().kind);
  EXPECT_FALSE(select.table_sources().front().table.has_value());
  ASSERT_EQ(5U, select.source_columns().size());
  EXPECT_EQ("type", select.source_columns()[0].name);
  ASSERT_EQ(6U, select.result_columns().size());
  EXPECT_EQ("INT", select.result_columns()[3].declared_type);
  EXPECT_EQ("sql", select.result_columns()[4].name);
  EXPECT_EQ("rowid", select.result_columns()[5].name);
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, select.result_columns()[5].declared_type);

  const BoundSelect alias = BindOrThrow("SELECT main.q.name FROM sqlite_schema AS q", catalog);
  EXPECT_EQ("name", alias.result_columns().front().name);

  ExpectBindError("SELECT sqlite_schema.* FROM sqlite_schema", catalog, BindErrorCode::NoSuchTable,
                  "no such table: sqlite_schema");
}

TEST(StatementBinder, GeneratesInsertDefaultsFromSchemaRatherThanMissingRecordValues) {
  struct Case {
    std::string_view expression;
    std::string_view extracted;
    std::string_view generated;
  };
  for (const auto& test : {
           Case{.expression = "5.00", .extracted = "5.00", .generated = "5.0"},
           Case{.expression = "5e0", .extracted = "5e0", .generated = "5.0"},
           Case{.expression = "-0009223372036854775808",
                .extracted = "-0009223372036854775808",
                .generated = "-9223372036854775808"},
           Case{.expression = "-((9223372036854775808))",
                .extracted = "-9223372036854775808",
                .generated = "-9223372036854775808"},
           Case{.expression = "-(+9223372036854775808)",
                .extracted = "-9223372036854775808",
                .generated = "-9223372036854775808"},
           Case{.expression = "-(-9223372036854775808)",
                .extracted = "9.2233720368547758e+18",
                .generated = "9.2233720368547758e+18"},
       }) {
    SCOPED_TRACE(test.expression);
    auto catalog = DefaultOwnerCatalog(
        ParseTree("CREATE TABLE DefaultOwner(value TEXT DEFAULT (" + std::string{test.expression} +
                  "))"),
        {std::make_shared<const SqlValue>(SqlValue::Text(std::string{test.extracted}))});
    const auto extracted = catalog->column(TableId{0}, ColumnId{0}).missing_record_value;
    std::shared_ptr<const SqlValue> generated;
    {
      std::string sql = "INSERT INTO DefaultOwner DEFAULT VALUES";
      BoundStatement statement = BindStatementOrThrow(sql, catalog);
      sql.assign(sql.size(), 'x');
      BoundStatement moved = std::move(statement);
      catalog.reset();
      const auto& insert = std::get<BoundInsert>(moved);
      ASSERT_EQ(1U, insert.target().columns.size());
      generated = insert.target().columns[0].default_value;
    }
    ASSERT_NE(nullptr, generated);
    EXPECT_EQ(test.generated, RequiredOptional(generated->text_value()).bytes());
    ASSERT_NE(nullptr, extracted);
    EXPECT_EQ(test.extracted, RequiredOptional(extracted->text_value()).bytes());
    EXPECT_NE(extracted.get(), generated.get());
  }
}

TEST(StatementBinder, GeneratesDefaultsOnlyForOmittedOrdinaryInsertColumns) {
  const auto catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    bool needs_default;
  };
  for (const auto& test : {
           Case{.sql = "INSERT INTO Items DEFAULT VALUES", .needs_default = true},
           Case{.sql = "INSERT INTO Items(id) VALUES(7)", .needs_default = true},
           Case{.sql = "INSERT INTO Items(_rowid_) VALUES(7)", .needs_default = true},
           Case{.sql = "INSERT INTO Items(Name,name) VALUES('first','unused')",
                .needs_default = false},
           Case{.sql = "INSERT INTO Items(Name) VALUES(NULL)", .needs_default = false},
           Case{.sql = "INSERT INTO Items VALUES(7,'supplied',8)", .needs_default = false},
       }) {
    SCOPED_TRACE(test.sql);
    const auto statement = BindStatementOrThrow(test.sql, catalog);
    const auto& insert = std::get<BoundInsert>(statement);
    EXPECT_EQ(nullptr, insert.target().columns[0].default_value);
    EXPECT_EQ(nullptr, insert.target().columns[2].default_value);
    const auto& value = insert.target().columns[1].default_value;
    EXPECT_EQ(test.needs_default, value != nullptr);
    if (value != nullptr) {
      EXPECT_EQ("seed", RequiredOptional(value->text_value()).bytes());
    }
  }
  const auto updated = BindStatementOrThrow("UPDATE Items SET Score=1", catalog);
  const auto removed = BindStatementOrThrow("DELETE FROM Items", catalog);
  EXPECT_EQ(nullptr, std::get<BoundUpdate>(updated).target().columns[1].default_value);
  EXPECT_EQ(nullptr, std::get<BoundDelete>(removed).target().columns[1].default_value);
}

TEST(StatementBinder, GeneratesDefaultNegationWithNativeArithmetic) {
  const auto catalog = DefaultOwnerCatalog(
      ParseTree("CREATE TABLE DefaultOwner(a BLOB DEFAULT(-'5.0'),b BLOB DEFAULT(-x'352e30'),"
                "c BLOB DEFAULT(-NULL),d TEXT DEFAULT(-'5.0'),e BLOB DEFAULT(-'not a number'),"
                "f BLOB DEFAULT(-x'352e300078'),g BLOB DEFAULT(-'  -2.5tail'))"),
      {std::make_shared<const SqlValue>(SqlValue::Integer(-5)),
       std::make_shared<const SqlValue>(SqlValue::Integer(-5)), std::make_shared<const SqlValue>(),
       std::make_shared<const SqlValue>(SqlValue::Text("-5")),
       std::make_shared<const SqlValue>(SqlValue::Integer(0)),
       std::make_shared<const SqlValue>(SqlValue::Integer(-5)),
       std::make_shared<const SqlValue>(SqlValue::Real(2.5))});
  const auto bound = BindStatement(ParseTree("INSERT INTO DefaultOwner DEFAULT VALUES"), catalog);
  ASSERT_TRUE(bound.has_value()) << bound.error().detail;
  const auto& columns = std::get<BoundInsert>(*bound).target().columns;
  ASSERT_EQ(7U, columns.size());
  for (const auto& column : columns) {
    ASSERT_NE(nullptr, column.default_value);
  }
  for (const std::size_t column : {0U, 1U, 5U}) {
    const auto& value = columns[column].default_value;
    ASSERT_NE(nullptr, value);
    EXPECT_EQ(SqlValueType::Real, value->type());
    EXPECT_EQ(-5.0, value->real_value());
  }
  ASSERT_NE(nullptr, columns[2].default_value);
  EXPECT_EQ(SqlValueType::Null, columns[2].default_value->type());
  EXPECT_EQ("-5.0", RequiredOptional(columns[3].default_value->text_value()).bytes());
  EXPECT_EQ(0, columns[4].default_value->integer_value());
  EXPECT_EQ(2.5, columns[6].default_value->real_value());
  EXPECT_EQ(SqlValueType::Integer,
            catalog->column(TableId{0}, ColumnId{0}).missing_record_value->type());
}

TEST(StatementBinder, GeneratesSignedNumericDefaultsBeforeGeneralSubtraction) {
  const auto catalog = DefaultOwnerCatalog(
      ParseTree("CREATE TABLE DefaultOwner(a BLOB DEFAULT(-0.0),b BLOB DEFAULT(-(-(-0.0))),"
                "c BLOB DEFAULT(-((9223372036854775808))),d BLOB DEFAULT(-0xffffffffffffffff))"),
      {std::make_shared<const SqlValue>(SqlValue::Real(-0.0)),
       std::make_shared<const SqlValue>(SqlValue::Real(-0.0)),
       std::make_shared<const SqlValue>(
           SqlValue::Integer(std::numeric_limits<std::int64_t>::min())),
       std::make_shared<const SqlValue>(SqlValue::Integer(1))});
  const auto bound = BindStatementOrThrow("INSERT INTO DefaultOwner DEFAULT VALUES", catalog);
  const auto& columns = std::get<BoundInsert>(bound).target().columns;
  ASSERT_EQ(4U, columns.size());
  for (const auto& column : columns) {
    ASSERT_NE(nullptr, column.default_value);
  }
  EXPECT_EQ(0x8000000000000000ULL,
            std::bit_cast<std::uint64_t>(RequiredOptional(columns[0].default_value->real_value())));
  EXPECT_EQ(0U,
            std::bit_cast<std::uint64_t>(RequiredOptional(columns[1].default_value->real_value())));
  EXPECT_EQ(std::numeric_limits<std::int64_t>::min(), columns[2].default_value->integer_value());
  EXPECT_EQ(1, columns[3].default_value->integer_value());
}

TEST(StatementBinder, KeepsSignedDefaultErrorsAtSelectedUseSites) {
  struct Case {
    std::string_view expression;
    std::string_view message;
  };
  constexpr std::array cases{
      Case{.expression = "-0x8_0000_0000_0000_000",
           .message = "hex literal too big: -0x8000000000000000"},
      Case{.expression = "-0x1_0000_0000_0000_0000",
           .message = "hex literal too big: -0x10000000000000000"},
      Case{.expression = "0x1_0000_0000_0000_0000",
           .message = "hex literal too big: 0x10000000000000000"},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.expression);
    const auto catalog =
        DefaultOwnerCatalog(ParseTree("CREATE TABLE DefaultOwner(a BLOB DEFAULT(" +
                                      std::string{test.expression} + "))"),
                            {std::make_shared<const SqlValue>(SqlValue::Integer(0))});
    constexpr std::string_view sql = "INSERT INTO DefaultOwner DEFAULT VALUES";
    const auto rejected = BindStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::InvalidLiteral, rejected.error().code);
    EXPECT_TRUE(rejected.error().value_requirement);
    EXPECT_EQ(test.message, rejected.error().detail);
    const auto span = Slice(Utf8View{sql}, rejected.error().span);
    ASSERT_TRUE(span.has_value());
    EXPECT_EQ("DefaultOwner", span->bytes());
    const auto supplied = BindStatementOrThrow("INSERT INTO DefaultOwner VALUES(1)", catalog);
    EXPECT_EQ(nullptr, std::get<BoundInsert>(supplied).target().columns[0].default_value);
    ExpectStatementBindError("INSERT INTO DefaultOwner VALUES(missing)", catalog,
                             BindErrorCode::NoSuchColumn, ErrorCode::Generic, "missing");
  }
}

TEST(StatementBinder, RetainsSelectedDefaultErrorOrderAndStatementUseSiteSpans) {
  const auto catalog = DefaultOwnerCatalog(
      ParseTree("CREATE TABLE DefaultOwner(a TEXT DEFAULT(0x10000000000000000),"
                "b TEXT DEFAULT(0x20000000000000000))"),
      {std::make_shared<const SqlValue>(SqlValue::Text("0x10000000000000000")),
       std::make_shared<const SqlValue>(SqlValue::Text("0x20000000000000000"))});
  struct Case {
    std::string_view sql;
    std::string_view detail;
    BindErrorCode code;
    bool schema_error;
  };
  for (const auto& test : {
           Case{.sql = "INSERT INTO DefaultOwner DEFAULT VALUES",
                .detail = "0x20000000000000000",
                .code = BindErrorCode::InvalidLiteral,
                .schema_error = true},
           Case{.sql = "INSERT INTO DefaultOwner(a) VALUES('supplied')",
                .detail = "0x20000000000000000",
                .code = BindErrorCode::InvalidLiteral,
                .schema_error = true},
           Case{.sql = "INSERT INTO DefaultOwner(b) VALUES('supplied')",
                .detail = "0x10000000000000000",
                .code = BindErrorCode::InvalidLiteral,
                .schema_error = true},
           Case{.sql = "INSERT INTO DefaultOwner(a) VALUES(missing)",
                .detail = "missing",
                .code = BindErrorCode::NoSuchColumn,
                .schema_error = false},
           Case{.sql = "INSERT INTO DefaultOwner(a) VALUES(0x30000000000000000)",
                .detail = "0x30000000000000000",
                .code = BindErrorCode::InvalidLiteral,
                .schema_error = false},
       }) {
    SCOPED_TRACE(test.sql);
    const auto result = BindStatement(ParseTree(test.sql), catalog);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(test.code, result.error().code);
    EXPECT_NE(std::string::npos, result.error().detail.find(test.detail));
    EXPECT_EQ(test.code == BindErrorCode::InvalidLiteral, result.error().value_requirement);
    const auto span = Slice(Utf8View{test.sql}, result.error().span);
    ASSERT_TRUE(span.has_value());
    if (test.schema_error) {
      EXPECT_EQ("DefaultOwner", span->bytes());
    }
  }
  for (const std::string_view sql : {
           "INSERT INTO DefaultOwner VALUES(NULL,NULL)",
           "INSERT INTO DefaultOwner(a,b) VALUES('first','second')",
           "UPDATE DefaultOwner SET a='changed'",
           "DELETE FROM DefaultOwner",
       }) {
    SCOPED_TRACE(sql);
    const auto result = BindStatement(ParseTree(sql), catalog);
    ASSERT_TRUE(result.has_value()) << result.error().detail;
  }
}

TEST(StatementBinder, PreservesSchemaNormalizedNullWithoutRelaxingStatementLiteralValidation) {
  const auto normalized_tree = [](std::string_view token) {
    const auto parsed =
        ParseTree("CREATE TABLE DefaultOwner(value TEXT DEFAULT(" + std::string{token} + "))");
    std::vector<Expression> expressions(parsed.expressions().begin(), parsed.expressions().end());
    for (auto& expression : expressions) {
      if (const auto* variable = std::get_if<VariableExpression>(&expression.payload)) {
        expression.payload = LiteralExpression{.kind = LiteralKind::Null, .token = variable->token};
      } else if (auto* literal = std::get_if<LiteralExpression>(&expression.payload)) {
        literal->kind = LiteralKind::Null;
      }
    }
    auto tree = SyntaxTree::Create(std::string{parsed.source().bytes()}, std::move(expressions),
                                   parsed.statement());
    if (!tree.has_value()) {
      throw std::runtime_error{tree.error().ToString()};
    }
    return std::move(*tree);
  };
  const auto catalog =
      DefaultOwnerCatalog(normalized_tree("?123"), {std::make_shared<const SqlValue>()});
  const auto defaults = BindStatementOrThrow("INSERT INTO DefaultOwner DEFAULT VALUES", catalog);
  const auto& insert = std::get<BoundInsert>(defaults);
  EXPECT_TRUE(insert.parameters().empty());
  const auto& value = insert.target().columns[0].default_value;
  ASSERT_NE(nullptr, value);
  EXPECT_EQ(SqlValueType::Null, value->type());
  const auto explicit_value = BindStatementOrThrow("INSERT INTO DefaultOwner VALUES(?1)", catalog);
  const auto& supplied = std::get<BoundInsert>(explicit_value);
  EXPECT_EQ(1U, supplied.parameters().size());
  EXPECT_EQ(nullptr, supplied.target().columns[0].default_value);

  const auto malformed_catalog =
      DefaultOwnerCatalog(normalized_tree("7"), {std::make_shared<const SqlValue>()});
  const auto malformed =
      BindStatement(ParseTree("INSERT INTO DefaultOwner DEFAULT VALUES"), malformed_catalog);
  ASSERT_FALSE(malformed.has_value());
  EXPECT_EQ(BindErrorCode::InternalInvariant, malformed.error().code);
  for (const std::string_view token : {"?123", "7"}) {
    SCOPED_TRACE(token);
    const auto ordinary = BindStatement(normalized_tree(token), MutationCatalog());
    ASSERT_FALSE(ordinary.has_value());
    EXPECT_EQ(BindErrorCode::InternalInvariant, ordinary.error().code);
  }

  const auto parsed =
      ParseTree("CREATE TABLE DefaultOwner(value TEXT DEFAULT(-0_9223372036854775808))");
  std::string malformed_source{parsed.source().bytes()};
  const auto numeric_begin = malformed_source.find("0_9223372036854775808");
  ASSERT_NE(std::string::npos, numeric_begin);
  malformed_source.replace(numeric_begin, 2U, "__");
  auto malformed_tree = SyntaxTree::Create(
      std::move(malformed_source),
      std::vector<Expression>{parsed.expressions().begin(), parsed.expressions().end()},
      parsed.statement());
  ASSERT_TRUE(malformed_tree.has_value());
  const auto malformed_minimum_catalog = DefaultOwnerCatalog(
      std::move(*malformed_tree),
      {std::make_shared<const SqlValue>(SqlValue::Text("-9223372036854775808"))});
  const auto malformed_minimum = BindStatement(ParseTree("INSERT INTO DefaultOwner DEFAULT VALUES"),
                                               malformed_minimum_catalog);
  ASSERT_FALSE(malformed_minimum.has_value());
  EXPECT_EQ(BindErrorCode::InternalInvariant, malformed_minimum.error().code);
}

TEST(StatementBinder, KeepsIneffectiveInsertInputsNameBoundWithoutGeneratingValues) {
  const auto catalog = MutationCatalog();
  for (const std::string_view expression : {
           "0x10000000000000000",
           "(SELECT 1,2)",
           "(SELECT sum((SELECT 1,2)))",
           "(VALUES(1,2),(3,4))",
           "('a' COLLATE missing_collation)='b'",
           "(SELECT 1 ORDER BY 1 COLLATE missing_collation)",
           "?5",
       }) {
    SCOPED_TRACE(expression);
    const std::string sql =
        "INSERT INTO Items(Name,name) VALUES(?1," + std::string{expression} + ")";
    const auto statement = BindStatementOrThrow(sql, catalog);
    const auto& insert = std::get<BoundInsert>(statement);
    ASSERT_EQ(2U, insert.values().size());
    EXPECT_TRUE(insert.values()[0].effective);
    EXPECT_FALSE(insert.values()[1].effective);
    EXPECT_EQ(expression == "?5" ? 5U : 1U, insert.parameters().size());
  }
}

TEST(StatementBinder, PreservesRequiredInsertErrorsAndEarlyConstruction) {
  const auto catalog = MutationCatalog();
  struct Case {
    std::string_view expression;
    BindErrorCode code;
    std::string_view detail;
  };
  for (const auto& test : {
           Case{"missing_value", BindErrorCode::NoSuchColumn, "missing_value"},
           Case{"abs(1,2)", BindErrorCode::WrongFunctionArity, "abs"},
           Case{"sum(1)", BindErrorCode::AggregateMisuse, "sum"},
           Case{"(SELECT 1 UNION ALL SELECT 1,2)", BindErrorCode::CompoundColumnCount, "columns"},
           Case{"(VALUES(0x10000000000000000),(1))", BindErrorCode::InvalidLiteral, "hex literal"},
           Case{"(VALUES(1),(0x10000000000000000))", BindErrorCode::InvalidLiteral, "hex literal"},
           Case{"(VALUES(abs(0x10000000000000000)),(1))", BindErrorCode::InvalidLiteral,
                "hex literal"},
       }) {
    SCOPED_TRACE(test.expression);
    const std::string sql =
        "INSERT INTO Items(Name,name) VALUES('kept'," + std::string{test.expression} + ")";
    ExpectStatementBindError(sql, catalog, test.code, ErrorCode::Generic, test.detail);
  }
  ExpectStatementBindError("INSERT INTO Items(Name,name) VALUES(0x10000000000000000,7)", catalog,
                           BindErrorCode::InvalidLiteral, ErrorCode::Generic, "hex literal");
  ExpectStatementBindError("INSERT INTO Items(Name,name,Score) VALUES('kept',?5,(SELECT 1,2))",
                           catalog, BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "sub-select returns 2 columns");
  ExpectStatementBindError(
      "INSERT INTO Items(Name,name,missing_target) VALUES('kept',missing_value,7)", catalog,
      BindErrorCode::NoSuchColumn, ErrorCode::Generic, "missing_target");
}

TEST(StatementBinder, BindsInsertUpdateAndDeleteAgainstOneCatalogSnapshot) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  BoundStatement insert_statement =
      BindStatementOrThrow("INSERT INTO main.Items(Name, id, name) VALUES(?1, ?2, ?3)", catalog);
  const auto& insert = std::get<BoundInsert>(insert_statement);
  EXPECT_EQ(catalog.get(), insert.catalog());
  EXPECT_EQ((CatalogVersion{.schema_cookie = 23, .generation = 11}),
            insert.required_catalog_version());
  EXPECT_EQ(TableId{0}, insert.target().table);
  EXPECT_EQ(RootPageId{2}, insert.target().root_page);
  EXPECT_EQ(std::optional<ColumnId>{ColumnId{0}}, insert.target().rowid_alias);
  ASSERT_EQ(3U, insert.target().columns.size());
  EXPECT_EQ("Name", insert.target().columns[1].name);
  EXPECT_EQ(nullptr, insert.target().columns[1].default_value);
  ASSERT_EQ(3U, insert.values().size());
  EXPECT_EQ(std::optional<ColumnId>{ColumnId{1}}, insert.values()[0].target.column);
  EXPECT_FALSE(insert.values()[0].target.rowid);
  EXPECT_TRUE(insert.values()[0].effective);
  EXPECT_EQ(std::optional<ColumnId>{ColumnId{0}}, insert.values()[1].target.column);
  EXPECT_TRUE(insert.values()[1].target.rowid);
  EXPECT_TRUE(insert.values()[1].effective);
  EXPECT_EQ(std::optional<ColumnId>{ColumnId{1}}, insert.values()[2].target.column);
  EXPECT_FALSE(insert.values()[2].effective);
  EXPECT_EQ(3U, insert.parameters().size());
  EXPECT_FALSE(insert.default_values());
  EXPECT_TRUE(insert.explicit_columns());

  BoundStatement update_statement =
      BindStatementOrThrow("UPDATE Items SET Name=?1, name=?2, rowid=id+1 WHERE Score>?3", catalog);
  const auto& update = std::get<BoundUpdate>(update_statement);
  ASSERT_EQ(3U, update.assignments().size());
  EXPECT_FALSE(update.assignments()[0].effective);
  EXPECT_TRUE(update.assignments()[1].effective);
  EXPECT_TRUE(update.assignments()[2].effective);
  EXPECT_TRUE(update.assignments()[2].target.rowid);
  EXPECT_TRUE(update.changes_rowid());
  EXPECT_TRUE(update.where_expression().has_value());
  EXPECT_EQ(3U, update.parameters().size());

  BoundStatement delete_statement = BindStatementOrThrow("DELETE FROM Items WHERE id=?1", catalog);
  const auto& delete_bound = std::get<BoundDelete>(delete_statement);
  EXPECT_EQ(TableId{0}, delete_bound.target().table);
  EXPECT_TRUE(delete_bound.where_expression().has_value());
  EXPECT_EQ(1U, delete_bound.parameters().size());

  BoundStatement indexed_statement =
      BindStatementOrThrow("INSERT INTO IndexedItems(Value) VALUES(?1)", catalog);
  const auto& indexed = std::get<BoundInsert>(indexed_statement);
  ASSERT_EQ(1U, indexed.target().indexes.size());
  const BoundIndexMaintenance& maintenance = indexed.target().indexes[0];
  EXPECT_EQ(IndexId{0}, maintenance.index);
  EXPECT_EQ(RootPageId{5}, maintenance.root_page);
  EXPECT_FALSE(maintenance.unique);
  EXPECT_EQ(1U, maintenance.key_term_count);
  ASSERT_EQ(2U, maintenance.terms.size());
  EXPECT_EQ(ColumnId{1}, maintenance.terms[0].column);
  EXPECT_FALSE(maintenance.terms[0].rowid);
  EXPECT_FALSE(maintenance.terms[1].column.has_value());
  EXPECT_TRUE(maintenance.terms[1].rowid);

  BoundStatement indexed_update_statement =
      BindStatementOrThrow("UPDATE IndexedItems SET Value=?1 WHERE id=?2", catalog);
  const auto& indexed_update = std::get<BoundUpdate>(indexed_update_statement);
  ASSERT_EQ(1U, indexed_update.target().indexes.size());
  EXPECT_EQ(IndexId{0}, indexed_update.target().indexes[0].index);

  BoundStatement indexed_delete_statement =
      BindStatementOrThrow("DELETE FROM IndexedItems WHERE id=?1", catalog);
  const auto& indexed_delete = std::get<BoundDelete>(indexed_delete_statement);
  ASSERT_EQ(1U, indexed_delete.target().indexes.size());
  EXPECT_EQ(IndexId{0}, indexed_delete.target().indexes[0].index);
}

TEST(StatementBinder, RejectsInvalidOrUnsafeMutationTargetsBeforePlanning) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  ExpectStatementBindError("INSERT INTO missing VALUES(1)", catalog, BindErrorCode::NoSuchTable,
                           ErrorCode::Generic, "no such table");
  ExpectStatementBindError("INSERT INTO Items(missing) VALUES(1)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic, "no such column");
  ExpectStatementBindError("INSERT INTO Items VALUES(1, 2)", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic, "values for");
  ExpectStatementBindError("INSERT INTO Items(Name) DEFAULT VALUES", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "0 values for 1 columns");
  ExpectStatementBindError("INSERT INTO Items(Name) VALUES(Name)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic, "no such column");
  ExpectStatementBindError("UPDATE IndexedItems SET Value=no_such_function()", catalog,
                           BindErrorCode::NoSuchFunction, ErrorCode::Generic, "no such function");
  ExpectStatementBindError("INSERT INTO wr(rowid) VALUES(1)", catalog, BindErrorCode::NoSuchColumn,
                           ErrorCode::Generic, "no such column");
  ExpectStatementBindError("UPDATE wr SET rowid=1", catalog, BindErrorCode::NoSuchColumn,
                           ErrorCode::Generic, "no such column");
  {
    const BindStatementResult bound_wr_del = BindStatement(ParseTree("DELETE FROM wr"), catalog);
    ASSERT_TRUE(bound_wr_del.has_value());
    const auto* del = std::get_if<BoundDelete>(&*bound_wr_del);
    ASSERT_NE(nullptr, del);
    EXPECT_TRUE(del->target().without_rowid);
  }
  const BindStatementResult dynamic_default =
      BindStatement(ParseTree("INSERT INTO DynamicDefault DEFAULT VALUES"), catalog);
  EXPECT_TRUE(dynamic_default.has_value());
}

TEST(StatementBinder, PreservesPinnedDuplicateTargetAndDefaultValuesRules) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  BoundStatement insert_statement = BindStatementOrThrow(
      "INSERT INTO Items(Name, name, rowid, id) VALUES(?1, ?2, ?3, ?4)", catalog);
  const auto& insert = std::get<BoundInsert>(insert_statement);
  ASSERT_EQ(4U, insert.values().size());
  EXPECT_TRUE(insert.values()[0].effective);
  EXPECT_FALSE(insert.values()[1].effective);
  EXPECT_FALSE(insert.values()[2].effective);
  EXPECT_TRUE(insert.values()[3].effective);
  EXPECT_TRUE(insert.values()[2].target.rowid);
  EXPECT_TRUE(insert.values()[3].target.rowid);
  EXPECT_EQ(4U, insert.parameters().size());

  BoundStatement update_statement =
      BindStatementOrThrow("UPDATE Items SET Name=?1, name=?2, rowid=?3, id=?4", catalog);
  const auto& update = std::get<BoundUpdate>(update_statement);
  ASSERT_EQ(4U, update.assignments().size());
  EXPECT_FALSE(update.assignments()[0].effective);
  EXPECT_TRUE(update.assignments()[1].effective);
  EXPECT_FALSE(update.assignments()[2].effective);
  EXPECT_TRUE(update.assignments()[3].effective);
  EXPECT_TRUE(update.changes_rowid());

  BoundStatement defaults_statement =
      BindStatementOrThrow("INSERT INTO Items DEFAULT VALUES", catalog);
  const auto& defaults = std::get<BoundInsert>(defaults_statement);
  EXPECT_TRUE(defaults.default_values());
  EXPECT_FALSE(defaults.explicit_columns());
  EXPECT_TRUE(defaults.values().empty());

  BoundStatement positional_statement =
      BindStatementOrThrow("INSERT INTO Items VALUES(?1, ?2, ?3)", catalog);
  const auto& positional = std::get<BoundInsert>(positional_statement);
  ASSERT_EQ(3U, positional.values().size());
  EXPECT_FALSE(positional.explicit_columns());
  EXPECT_TRUE(positional.values()[0].target.rowid);
  EXPECT_EQ(std::optional<ColumnId>{ColumnId{2}}, positional.values()[2].target.column);

  BoundStatement shadowed_statement =
      BindStatementOrThrow("UPDATE Shadowed SET rowid=?1, _rowid_=?2", catalog);
  const auto& shadowed = std::get<BoundUpdate>(shadowed_statement);
  ASSERT_EQ(2U, shadowed.assignments().size());
  EXPECT_EQ(std::optional<ColumnId>{ColumnId{0}}, shadowed.assignments()[0].target.column);
  EXPECT_FALSE(shadowed.assignments()[0].target.rowid);
  EXPECT_FALSE(shadowed.assignments()[1].target.column.has_value());
  EXPECT_TRUE(shadowed.assignments()[1].target.rowid);
  EXPECT_TRUE(shadowed.assignments()[0].effective);
  EXPECT_TRUE(shadowed.assignments()[1].effective);
}

TEST(StatementBinder, AdmitsCreateDefaultsBeforeSelectedValueGeneration) {
  const auto bound =
      BindStatement(ParseTree("CREATE TABLE WideDefault(a BLOB DEFAULT(0x10000000000000000))"),
                    MutationCatalog());
  ASSERT_TRUE(bound.has_value()) << bound.error().detail;
  const auto& create = std::get<BoundCreateTable>(*bound);
  EXPECT_FALSE(create.no_op());
  EXPECT_EQ("CREATE TABLE WideDefault(a BLOB DEFAULT(0x10000000000000000))",
            create.canonical_sql());
  EXPECT_EQ("(0x10000000000000000)", CreateDefaultText(create, ColumnId{0}));
  for (const std::string_view expression :
       {"(-0x10000000000000000)", "(-0x8000000000000000)", "(-'5.0')", "(-x'352e30')", "(-NULL)",
        "(-FALSE)", "(+(+TRUE))", "(-((9223372036854775808)))"}) {
    SCOPED_TRACE(expression);
    const auto statement = BindStatementOrThrow(
        "CREATE TABLE LiteralDefault(a DEFAULT" + std::string{expression} + ")", MutationCatalog());
    EXPECT_EQ(expression, CreateDefaultText(std::get<BoundCreateTable>(statement), ColumnId{0}));
  }
}

TEST(StatementBinder, RetainsCreateDefaultSyntaxAfterSourceOwnersAreReleased) {
  std::optional<BoundStatement> published;
  {
    std::string sql =
        "CREATE TABLE IF NOT EXISTS main.\"OwnedDefaults\"("
        "no_default TEXT,explicit_null TEXT DEFAULT NULL,"
        "spelling TEXT DEFAULT (-0_0.00),quoted TEXT DEFAULT \"FALSE\","
        "TRUE INTEGER,truth INTEGER DEFAULT(+TRUE))";
    auto tree = ParseTree(sql);
    auto bound = BindStatement(std::move(tree), MutationCatalog());
    ASSERT_TRUE(bound.has_value()) << bound.error().detail;
    published.emplace(std::move(*bound));
    sql.assign(sql.size(), 'x');
  }
  BoundStatement moved = std::move(*published);
  published.reset();
  const auto& create = std::get<BoundCreateTable>(moved);
  ASSERT_EQ(6U, create.columns().size());
  EXPECT_FALSE(create.columns()[0].default_expression.has_value());
  EXPECT_FALSE(create.columns()[4].default_expression.has_value());
  EXPECT_EQ("NULL", CreateDefaultText(create, ColumnId{1}));
  EXPECT_EQ("(-0_0.00)", CreateDefaultText(create, ColumnId{2}));
  EXPECT_EQ("\"FALSE\"", CreateDefaultText(create, ColumnId{3}));
  EXPECT_EQ("(+TRUE)", CreateDefaultText(create, ColumnId{5}));
  EXPECT_TRUE(create.source().bytes().starts_with("CREATE TABLE IF NOT EXISTS main."));
  EXPECT_TRUE(create.canonical_sql().starts_with("CREATE TABLE \"OwnedDefaults\"("));
}

TEST(StatementBinder, RejectsNonconstantCreateDefaultsBeforeValueGeneration) {
  const auto catalog = MutationCatalog();
  for (const std::string_view expression : {"(\"FALSE\")", "(\"TRUE\")", "([FALSE])", "(`TRUE`)",
                                            "(a)", "(d.FALSE)", "(?)", "(-(\"FALSE\"))"}) {
    SCOPED_TRACE(expression);
    const std::string sql = "CREATE TABLE InvalidDefault(a DEFAULT" + std::string{expression} + ")";
    const auto rejected = BindStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::InvalidDefault, rejected.error().code);
    EXPECT_EQ(ErrorCode::Generic, rejected.error().base_error_code());
    EXPECT_EQ("default value of column [a] is not constant", rejected.error().detail);
    EXPECT_FALSE(rejected.error().value_requirement);
    const auto location = Slice(Utf8View{sql}, rejected.error().span);
    ASSERT_TRUE(location.has_value());
    EXPECT_EQ(expression, location->bytes());
  }
}

TEST(StatementBinder, SelectsLastCreateDefaultWithoutChangingErrorOrdering) {
  const auto catalog = MutationCatalog();
  const auto replaced = BindStatementOrThrow(
      "CREATE TABLE Repeated(a DEFAULT(0x10000000000000000) DEFAULT 2,"
      "b DEFAULT 2 DEFAULT(0x10000000000000000),c DEFAULT 1 DEFAULT NULL)",
      catalog);
  const auto& create = std::get<BoundCreateTable>(replaced);
  ASSERT_EQ(3U, create.columns().size());
  EXPECT_EQ("2", CreateDefaultText(create, ColumnId{0}));
  EXPECT_EQ("(0x10000000000000000)", CreateDefaultText(create, ColumnId{1}));
  EXPECT_EQ("NULL", CreateDefaultText(create, ColumnId{2}));

  for (const std::string_view sql : {"CREATE TABLE Repeated(a DEFAULT(\"FALSE\") DEFAULT 2)",
                                     "CREATE TABLE Repeated(a DEFAULT 2 DEFAULT(\"FALSE\"))",
                                     "CREATE TABLE Repeated(A DEFAULT(\"FALSE\"),a)"}) {
    ExpectStatementBindError(sql, catalog, BindErrorCode::InvalidDefault, ErrorCode::Generic,
                             "is not constant");
  }
  ExpectStatementBindError("CREATE TABLE Repeated(A DEFAULT(0x10000000000000000),a)", catalog,
                           BindErrorCode::DuplicateColumn, ErrorCode::Generic,
                           "duplicate column name: a");
  const auto no_op = BindStatementOrThrow(
      "CREATE TABLE IF NOT EXISTS Items(a DEFAULT(\"FALSE\") DEFAULT(0x10000000000000000))",
      catalog);
  const auto& existing = std::get<BoundCreateTable>(no_op);
  EXPECT_TRUE(existing.no_op());
  EXPECT_TRUE(existing.columns().empty());
}

TEST(StatementBinder, RejectsMalformedCreateDefaultTokensWithoutMaterializing) {
  struct Case {
    std::string_view valid;
    std::string_view malformed;
  };
  constexpr std::array cases{
      Case{.valid = "1_12", .malformed = "1__2"},
      Case{.valid = "1.25", .malformed = "1_.5"},
      Case{.valid = "0x1a", .malformed = "0xg0"},
      Case{.valid = "'ok'", .malformed = "'bad"},
  };
  const auto catalog = MutationCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.malformed);
    const auto parsed = ParseTree("CREATE TABLE DefaultToken(a DEFAULT(" + std::string{test.valid} +
                                  ") DEFAULT 2)");
    std::string source{parsed.source().bytes()};
    source.replace(source.find(test.valid), test.valid.size(), test.malformed);
    auto malformed = SyntaxTree::Create(
        std::move(source),
        std::vector<Expression>{parsed.expressions().begin(), parsed.expressions().end()},
        parsed.statement());
    ASSERT_TRUE(malformed.has_value()) << malformed.error().ToString();
    const auto rejected = BindStatement(std::move(*malformed), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::InternalInvariant, rejected.error().code);
    EXPECT_EQ("literal token does not match its AST kind: " + std::string{test.malformed},
              rejected.error().detail);
  }
}

TEST(StatementBinder, BindsCreateTableAndTransactionControlMetadata) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  BoundStatement create_statement = BindStatementOrThrow(
      "CREATE TABLE IF NOT EXISTS main.\"New Table\" ("
      "id INTEGER PRIMARY KEY, "
      "name TEXT NOT NULL DEFAULT 'x', "
      "score REAL"
      ")",
      catalog);
  const auto& create = std::get<BoundCreateTable>(create_statement);
  EXPECT_EQ("New Table", create.table_name());
  EXPECT_TRUE(create.if_not_exists());
  EXPECT_FALSE(create.no_op());
  EXPECT_EQ(
      "CREATE TABLE \"New Table\" (id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT 'x', "
      "score REAL)",
      create.canonical_sql());
  ASSERT_EQ(3U, create.columns().size());
  EXPECT_EQ(std::optional<ColumnId>{ColumnId{0}}, create.rowid_alias());
  EXPECT_TRUE(create.columns()[1].not_null);
  EXPECT_EQ("'x'", CreateDefaultText(create, ColumnId{1}));

  BoundStatement no_op_statement =
      BindStatementOrThrow("CREATE TABLE IF NOT EXISTS Items(a UNIQUE)", catalog);
  const auto& no_op = std::get<BoundCreateTable>(no_op_statement);
  EXPECT_TRUE(no_op.no_op());

  BoundStatement begin_statement = BindStatementOrThrow("BEGIN IMMEDIATE", catalog);
  const auto& begin = std::get<BoundBeginTransaction>(begin_statement);
  EXPECT_EQ(BeginTransactionMode::Immediate, begin.mode);
  BoundStatement savepoint_statement = BindStatementOrThrow("SAVEPOINT \"CaseName\"", catalog);
  const auto& savepoint = std::get<BoundSavepoint>(savepoint_statement);
  EXPECT_EQ("CaseName", savepoint.name);
  EXPECT_TRUE(std::holds_alternative<BoundCommitTransaction>(
      BindStatementOrThrow("END TRANSACTION", catalog)));
  EXPECT_TRUE(std::holds_alternative<BoundRollbackToSavepoint>(
      BindStatementOrThrow("ROLLBACK TO SAVEPOINT CaseName", catalog)));
}

TEST(StatementBinder, RetainsSupportedCreateDefaultsWithColumnAffinity) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  BoundStatement statement = BindStatementOrThrow(
      "CREATE TABLE Defaults("
      "a TEXT DEFAULT word, "
      "b INTEGER DEFAULT -2, "
      "c BLOB DEFAULT X'0A', "
      "d TEXT DEFAULT NULL, "
      "e NUMERIC DEFAULT true"
      ")",
      catalog);
  const auto& create = std::get<BoundCreateTable>(statement);
  ASSERT_EQ(5U, create.columns().size());

  constexpr std::array expressions{"word", "-2", "X'0A'", "NULL", "true"};
  constexpr std::array affinities{TypeAffinity::Text, TypeAffinity::Integer, TypeAffinity::Blob,
                                  TypeAffinity::Text, TypeAffinity::Numeric};
  for (std::size_t column = 0; column < expressions.size(); ++column) {
    EXPECT_EQ(expressions[column], CreateDefaultText(create, ColumnId{column}));
    EXPECT_EQ(affinities[column], create.columns()[column].affinity);
  }
}

TEST(StatementBinder, MaterializesDeepSignedDefaultsOnTheDefaultStack) {
  std::string negative;
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    negative += "- ";
  }
  const std::string sql = "CREATE TABLE DefaultOwner(a INTEGER DEFAULT (" + std::string(500U, '+') +
                          "1),b INTEGER DEFAULT (" + negative + "1),c NUMERIC DEFAULT (" +
                          negative + "9223372036854775808),d TEXT DEFAULT(-((" +
                          std::string(500U, '+') + "9223372036854775808))))";
  const auto declaration = BindStatementOrThrow(sql, MutationCatalog());
  const auto& create = std::get<BoundCreateTable>(declaration);
  ASSERT_EQ(4U, create.columns().size());
  EXPECT_EQ("(" + std::string(500U, '+') + "1)", CreateDefaultText(create, ColumnId{0}));
  EXPECT_EQ("(" + negative + "1)", CreateDefaultText(create, ColumnId{1}));
  const auto catalog = DefaultOwnerCatalog(
      ParseTree(sql), {std::make_shared<const SqlValue>(SqlValue::Integer(1)),
                       std::make_shared<const SqlValue>(SqlValue::Integer(1)),
                       std::make_shared<const SqlValue>(SqlValue::Real(9223372036854775808.0)),
                       std::make_shared<const SqlValue>(SqlValue::Text("-9223372036854775808"))});
  const auto statement = BindStatementOrThrow("INSERT INTO DefaultOwner DEFAULT VALUES", catalog);
  const auto& insert = std::get<BoundInsert>(statement);
  ASSERT_EQ(4U, insert.target().columns.size());
  for (std::size_t column = 0; column < 2U; ++column) {
    ASSERT_NE(nullptr, insert.target().columns[column].default_value);
    EXPECT_EQ(1, RequiredOptional(insert.target().columns[column].default_value->integer_value()));
  }
  ASSERT_NE(nullptr, insert.target().columns[2].default_value);
  EXPECT_EQ(SqlValueType::Real, insert.target().columns[2].default_value->type());
  EXPECT_DOUBLE_EQ(9223372036854775808.0,
                   RequiredOptional(insert.target().columns[2].default_value->real_value()));
  ASSERT_NE(nullptr, insert.target().columns[3].default_value);
  EXPECT_EQ("-9223372036854775808",
            RequiredOptional(insert.target().columns[3].default_value->text_value()).bytes());
}

TEST(StatementBinder, BindsSimpleCreateIndexMetadata) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  BoundStatement statement = BindStatementOrThrow(
      "CREATE UNIQUE INDEX IF NOT EXISTS main.items_name_score "
      "ON Items((Name COLLATE NOCASE) DESC,Score,id)",
      catalog);
  const auto& create = std::get<BoundCreateIndex>(statement);
  EXPECT_EQ(catalog.get(), create.catalog());
  EXPECT_EQ(TableId{0}, create.table());
  EXPECT_EQ(RootPageId{2}, create.table_root_page());
  EXPECT_EQ("items_name_score", create.index_name());
  EXPECT_EQ("Items", create.table_name());
  EXPECT_TRUE(create.unique());
  EXPECT_FALSE(create.unique_not_null());
  EXPECT_TRUE(create.if_not_exists());
  EXPECT_FALSE(create.no_op());
  EXPECT_EQ("CREATE UNIQUE INDEX items_name_score ON Items((Name COLLATE NOCASE) DESC,Score,id)",
            create.canonical_sql());
  ASSERT_EQ(3U, create.terms().size());
  EXPECT_EQ(ColumnId{1}, create.terms()[0].column);
  EXPECT_EQ("NOCASE", create.terms()[0].collation_name);
  EXPECT_EQ(SortOrder::Descending, create.terms()[0].order);
  EXPECT_FALSE(create.terms()[0].rowid);
  EXPECT_EQ(TypeAffinity::Real, create.terms()[1].affinity);
  EXPECT_TRUE(create.terms()[2].rowid);

  BoundStatement no_op_statement = BindStatementOrThrow(
      "CREATE INDEX IF NOT EXISTS idx_items_value ON IndexedItems(no_such_column)", catalog);
  EXPECT_TRUE(std::get<BoundCreateIndex>(no_op_statement).no_op());

  const CatalogSnapshotPtr collated_catalog = TestCatalog();
  BoundStatement derived_statement =
      BindStatementOrThrow("CREATE INDEX items_name ON Items(Name)", collated_catalog);
  const auto& derived = std::get<BoundCreateIndex>(derived_statement);
  ASSERT_EQ(1U, derived.terms().size());
  EXPECT_EQ("NOCASE", derived.terms()[0].collation_name);
}

TEST(StatementBinder, DispatchesSelectAndValidatesTransactionBindingInputs) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  EXPECT_TRUE(
      std::holds_alternative<BoundSelect>(BindStatementOrThrow("SELECT Name FROM Items", catalog)));
  EXPECT_TRUE(std::holds_alternative<BoundReleaseSavepoint>(
      BindStatementOrThrow("RELEASE SAVEPOINT name", catalog)));

  const BindStatementResult null_catalog = BindStatement(ParseTree("BEGIN"), CatalogSnapshotPtr{});
  ASSERT_FALSE(null_catalog.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, null_catalog.error().code);

  EXPECT_TRUE(std::holds_alternative<BoundCreateIndex>(
      BindStatementOrThrow("CREATE INDEX new_index ON Items(Name)", catalog)));
}

TEST(StatementBinder, RejectsUnsupportedCreateIndexShapes) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  ExpectStatementBindError("CREATE INDEX missing_table ON nope(value)", catalog,
                           BindErrorCode::NoSuchTable, ErrorCode::Generic, "no such table");
  ExpectStatementBindError("CREATE INDEX missing_column ON Items(nope)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic, "no such column");
  const BoundCreateIndex expr_idx = std::get<BoundCreateIndex>(
      BindStatementOrThrow("CREATE INDEX expression_index ON Items(Name||'x')", catalog));
  ASSERT_EQ(1U, expr_idx.terms().size());
  EXPECT_TRUE(expr_idx.terms()[0].expression.has_value());
  EXPECT_FALSE(expr_idx.unique_not_null());
  ExpectStatementBindError("CREATE INDEX expr_param ON Items(Score+?1)", catalog,
                           BindErrorCode::InvalidInput, ErrorCode::Misuse, "parameters");
  ExpectStatementBindError("CREATE INDEX expr_subq ON Items((SELECT 1))", catalog,
                           BindErrorCode::InvalidInput, ErrorCode::Misuse, "subqueries");
  ExpectStatementBindError("CREATE INDEX expr_time ON Items(CURRENT_TIMESTAMP)", catalog,
                           BindErrorCode::InvalidInput, ErrorCode::Misuse, "non-deterministic");
  ExpectStatementBindError("CREATE INDEX expr_agg ON Items(count(Score))", catalog,
                           BindErrorCode::AggregateMisuse, ErrorCode::Generic, "aggregate");
  ExpectStatementBindError("CREATE INDEX expr_win ON Items(sum(Score) OVER ())", catalog,
                           BindErrorCode::AggregateMisuse, ErrorCode::Generic, "window");
  ExpectStatementBindError("CREATE INDEX expr_qual ON Items(Items.Score+1)", catalog,
                           BindErrorCode::InvalidInput, ErrorCode::Misuse, "\".\"");
  ExpectStatementBindError("CREATE INDEX expr_rowid ON Items(rowid+1)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic, "no such column");
  ExpectStatementBindError("CREATE INDEX partial_param ON Items(Name) WHERE Score>?1", catalog,
                           BindErrorCode::InvalidInput, ErrorCode::Misuse, "parameters");
  ExpectStatementBindError("CREATE INDEX partial_subq ON Items(Name) WHERE Score IN (SELECT 1)",
                           catalog, BindErrorCode::InvalidInput, ErrorCode::Misuse, "subqueries");
  ExpectStatementBindError("CREATE INDEX partial_time ON Items(Name) WHERE Name=CURRENT_TIMESTAMP",
                           catalog, BindErrorCode::InvalidInput, ErrorCode::Misuse,
                           "non-deterministic");
  ExpectStatementBindError("CREATE INDEX partial_agg ON Items(Name) WHERE count(Score)>0", catalog,
                           BindErrorCode::AggregateMisuse, ErrorCode::Generic, "aggregate");
  ExpectStatementBindError("CREATE INDEX partial_col ON Items(Name) WHERE MissingCol>0", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic, "no such column");
  ExpectStatementBindError("CREATE INDEX partial_qual ON Items(Name) WHERE Other.Score>0", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic, "no such column");
  ExpectStatementBindError("CREATE INDEX bad_collation ON Items(Name COLLATE missing)", catalog,
                           BindErrorCode::NoSuchCollation, ErrorCode::Generic, "missing");
  ExpectStatementBindError(
      "CREATE INDEX partial_bad_coll ON Items(Name) WHERE Name='x' COLLATE missing", catalog,
      BindErrorCode::NoSuchCollation, ErrorCode::Generic, "missing");
  // Non-deterministic scalar function in partial index WHERE is rejected.
  constexpr std::array<ScalarFunction, 1> kNonDetFunctions{
      ScalarFunction{"volatile_fn", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, StubScalar},
  };
  const FunctionRegistry custom_fns{kNonDetFunctions};
  const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  const BindStatementResult nondet_bound = BindStatement(
      ParseTree("CREATE INDEX partial_nondet ON Items(Name) WHERE Score>volatile_fn()"), catalog,
      BindEnvironment{custom_fns, collations, 17});
  ASSERT_FALSE(nondet_bound.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, nondet_bound.error().code);
  EXPECT_NE(std::string_view::npos, nondet_bound.error().detail.find("non-deterministic"));

  const BoundStatement valid_partial = BindStatementOrThrow(
      "CREATE INDEX partial_index ON Items(Name) WHERE Items.Score>0 AND rowid>0", catalog);
  const auto& bound_partial = std::get<BoundCreateIndex>(valid_partial);
  EXPECT_TRUE(bound_partial.partial_predicate().has_value());
  EXPECT_NE(nullptr, bound_partial.virtual_target());
  ExpectStatementBindError("CREATE INDEX sqlite_private ON Items(Name)", catalog,
                           BindErrorCode::ObjectNameReserved, ErrorCode::Generic, "reserved");
  ExpectStatementBindError("CREATE INDEX Items ON Items(Name)", catalog,
                           BindErrorCode::TableAlreadyExists, ErrorCode::Generic,
                           "already a table");
  ExpectStatementBindError("CREATE INDEX idx_items_value ON IndexedItems(Value)", catalog,
                           BindErrorCode::IndexAlreadyExists, ErrorCode::Generic, "already exists");
  ExpectStatementBindError("CREATE INDEX wr_bad_where ON wr(key) WHERE rowid>0", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic, "no such column");
  {
    const BoundStatement wr_index =
        BindStatementOrThrow("CREATE INDEX wr_index ON wr(key)", catalog);
    const auto& bound_wr = std::get<BoundCreateIndex>(wr_index);
    EXPECT_TRUE(bound_wr.without_rowid());
    EXPECT_TRUE(bound_wr.suffix_terms().empty());
  }
}

TEST(StatementBinder, ResolvesAnalyzeDatabaseTableAndIndexScopes) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  BoundStatement database_statement = BindStatementOrThrow("ANALYZE main", catalog);
  const auto& database = std::get<BoundAnalyze>(database_statement);
  EXPECT_EQ(BoundAnalyzeScope::Database, database.scope());
  EXPECT_FALSE(database.stat1_root_page().has_value());
  EXPECT_FALSE(database.indexes().empty());
  EXPECT_FALSE(database.tables().empty());

  BoundStatement table_statement = BindStatementOrThrow("ANALYZE IndexedItems", catalog);
  const auto& table = std::get<BoundAnalyze>(table_statement);
  EXPECT_EQ(BoundAnalyzeScope::Table, table.scope());
  EXPECT_EQ("IndexedItems", table.scope_name());
  ASSERT_EQ(1U, table.indexes().size());
  EXPECT_EQ("idx_items_value", table.indexes()[0].index_name);
  EXPECT_TRUE(table.tables().empty());

  BoundStatement index_statement = BindStatementOrThrow("ANALYZE main.idx_items_value", catalog);
  const auto& index = std::get<BoundAnalyze>(index_statement);
  EXPECT_EQ(BoundAnalyzeScope::Index, index.scope());
  EXPECT_EQ("idx_items_value", index.scope_name());
  ASSERT_EQ(1U, index.indexes().size());
  EXPECT_EQ(1U, index.indexes()[0].key_term_count);
  ASSERT_EQ(2U, index.indexes()[0].columns.size());
  const auto catalog_index = catalog->FindIndex("idx_items_value");
  ASSERT_TRUE(catalog_index.has_value());
  EXPECT_EQ(catalog->index(*catalog_index).unique, index.indexes()[0].unique);
  EXPECT_EQ(catalog->index(*catalog_index).unique_not_null, index.indexes()[0].unique_not_null);
  EXPECT_FALSE(index.indexes()[0].primary_without_rowid);
  bool found_primary = false;
  for (const auto& analyzed : database.indexes()) {
    if (analyzed.index_name == "wr") {
      found_primary = true;
      EXPECT_TRUE(analyzed.primary_without_rowid);
    }
  }
  EXPECT_TRUE(found_primary);

  ExpectStatementBindError("ANALYZE missing", catalog, BindErrorCode::NoSuchTable,
                           ErrorCode::Generic, "no such table or index");
  ExpectStatementBindError("ANALYZE temp.Items", catalog, BindErrorCode::UnsupportedFeature,
                           ErrorCode::Generic, "main schema");
}

TEST(StatementBinder, RejectsUnsupportedCreateTableShapes) {
  const CatalogSnapshotPtr catalog = MutationCatalog();

  ExpectStatementBindError("CREATE TABLE sqlite_private(id)", catalog,
                           BindErrorCode::ObjectNameReserved, ErrorCode::Generic,
                           "reserved for internal use");
  ExpectStatementBindError("CREATE TABLE idx_items_value(id)", catalog,
                           BindErrorCode::TableAlreadyExists, ErrorCode::Generic,
                           "already an index");
  ExpectStatementBindError("CREATE TABLE bad(A, a)", catalog, BindErrorCode::DuplicateColumn,
                           ErrorCode::Generic, "duplicate column");

  ExpectStatementBindError("CREATE TABLE bad(value TEXT DEFAULT (SELECT 1))", catalog,
                           BindErrorCode::InvalidDefault, ErrorCode::Generic, "not constant");

  ExpectStatementBindError("CREATE TABLE bad(value TEXT) WITHOUT ROWID", catalog,
                           BindErrorCode::InvalidInput, ErrorCode::Misuse, "PRIMARY KEY missing");
  ExpectStatementBindError("CREATE TABLE bad(id INTEGER PRIMARY KEY AUTOINCREMENT) WITHOUT ROWID",
                           catalog, BindErrorCode::InvalidInput, ErrorCode::Misuse,
                           "AUTOINCREMENT not allowed");
  ExpectStatementBindError("CREATE TABLE bad(id INT PRIMARY KEY, CHECK(rowid>0)) WITHOUT ROWID",
                           catalog, BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column");
  {
    const BindStatementResult bound = BindStatement(
        ParseTree("CREATE TABLE wr_ok(k INT PRIMARY KEY, v TEXT) WITHOUT ROWID"), catalog);
    ASSERT_TRUE(bound.has_value());
    const auto* create = std::get_if<BoundCreateTable>(&*bound);
    ASSERT_NE(nullptr, create);
    EXPECT_TRUE(create->without_rowid());
    EXPECT_FALSE(create->rowid_alias().has_value());
    ASSERT_EQ(1U, create->auto_indexes().size());
    EXPECT_TRUE(create->auto_indexes()[0].is_primary_key);
  }

  // CREATE TEMP TABLE binds into the temp schema (database_index = kTempDatabaseIndex).
  {
    const BindStatementResult bound =
        BindStatement(ParseTree("CREATE TEMP TABLE temp_items(id)"), catalog);
    ASSERT_TRUE(bound.has_value());
    const auto* create = std::get_if<BoundCreateTable>(&*bound);
    ASSERT_NE(nullptr, create);
    EXPECT_EQ(kTempDatabaseIndex, create->database_index());
    EXPECT_EQ("temp", create->schema_name());
    EXPECT_EQ("temp_items", create->table_name());
  }
}

TEST(Binder, AppliesAliasPrecedenceAndPreservesPerReferenceEvaluation) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT abs(?) AS x, FALSE AS flag FROM Items "
      "WHERE x > 0 OR 0.5 IS flag",
      catalog);

  ASSERT_TRUE(select.where_expression().has_value());
  const auto& logical_or = std::get<BoundBinaryExpression>(
      select.expression(RequiredOptional(select.where_expression())).payload);
  EXPECT_EQ(BoundBinaryOperation::LogicalOr, logical_or.operation);

  const auto& comparison =
      std::get<BoundComparisonExpression>(select.expression(logical_or.left).payload);
  const auto& alias =
      std::get<BoundAliasReferenceExpression>(select.expression(comparison.left).payload);
  EXPECT_EQ(select.result_columns()[0].expression, alias.target);

  const auto& truth =
      std::get<BoundTruthTestExpression>(select.expression(logical_or.right).payload);
  EXPECT_EQ(BoundTruthValue::False, truth.expected);
  EXPECT_FALSE(truth.negated);

  const BoundSelect source_precedence =
      BindOrThrow("SELECT Score AS Name FROM Items WHERE Name=0", catalog);
  const auto& source_comparison = std::get<BoundComparisonExpression>(
      source_precedence.expression(RequiredOptional(source_precedence.where_expression())).payload);
  const auto& source_column =
      std::get<BoundColumnExpression>(source_precedence.expression(source_comparison.left).payload);
  EXPECT_EQ(BoundSourceColumnId{1}, source_column.column);

  const BoundSelect first_alias =
      BindOrThrow("SELECT Score AS x, Name AS x FROM Items WHERE x=0", catalog);
  const auto& duplicate_comparison = std::get<BoundComparisonExpression>(
      first_alias.expression(RequiredOptional(first_alias.where_expression())).payload);
  const auto& duplicate_alias = std::get<BoundAliasReferenceExpression>(
      first_alias.expression(duplicate_comparison.left).payload);
  EXPECT_EQ(first_alias.result_columns()[0].expression, duplicate_alias.target);
}

TEST(Binder, DefersUnusedCollationsAndResolvesSelectedCollations) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect unused = BindOrThrow(
      "SELECT Value, Value COLLATE missing, abs(Value COLLATE missing) "
      "FROM CustomCollation",
      catalog);

  const BoundExpression& natural = ResultExpression(unused, 0);
  ASSERT_TRUE(natural.properties.collation.has_value());
  EXPECT_EQ("missing", CollationName(unused, *natural.properties.collation));
  EXPECT_FALSE(natural.properties.has_explicit_collation);

  const BoundExpression& explicit_collation = ResultExpression(unused, 1);
  ASSERT_TRUE(explicit_collation.properties.collation.has_value());
  EXPECT_EQ("missing", CollationName(unused, *explicit_collation.properties.collation));
  EXPECT_TRUE(explicit_collation.properties.has_explicit_collation);

  const auto& abs_call = std::get<BoundScalarCallExpression>(ResultExpression(unused, 2).payload);
  EXPECT_EQ("abs", FunctionName(unused, abs_call.function));
  EXPECT_EQ("BINARY", CollationName(unused, abs_call.collation));
  EXPECT_TRUE(ResultExpression(unused, 2).properties.has_explicit_collation);

  const BoundSelect comparisons =
      BindOrThrow("SELECT Name='A', 'A'=Name, Name COLLATE BINARY='A' FROM Items", catalog);
  const auto& left_column =
      std::get<BoundComparisonExpression>(ResultExpression(comparisons, 0).payload);
  const auto& right_column =
      std::get<BoundComparisonExpression>(ResultExpression(comparisons, 1).payload);
  const auto& explicit_binary =
      std::get<BoundComparisonExpression>(ResultExpression(comparisons, 2).payload);
  EXPECT_EQ("NOCASE", CollationName(comparisons, left_column.collation));
  EXPECT_EQ("NOCASE", CollationName(comparisons, right_column.collation));
  EXPECT_EQ("BINARY", CollationName(comparisons, explicit_binary.collation));

  const BoundSelect null_tests =
      BindOrThrow("SELECT Value IS NULL, Value IS NOT (NULL) FROM CustomCollation", catalog);
  for (std::size_t index = 0; index < null_tests.result_columns().size(); ++index) {
    const auto& comparison =
        std::get<BoundComparisonExpression>(ResultExpression(null_tests, index).payload);
    EXPECT_EQ(TypeAffinity::None, comparison.affinity);
    EXPECT_EQ("BINARY", CollationName(null_tests, comparison.collation));
  }

  ExpectBindError("SELECT Value='x' FROM CustomCollation", catalog, BindErrorCode::NoSuchCollation,
                  "no such collation sequence: missing");
  ExpectBindError("SELECT nullif(Value COLLATE missing,'x') FROM CustomCollation", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT Value IS +NULL FROM CustomCollation", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT Value IS (NULL COLLATE missing) FROM CustomCollation", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT NULL AS n FROM CustomCollation WHERE Value IS n", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
}

TEST(Binder, ResolvesEagerLazyConditionalAndLikelihoodFunctions) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT min(Name,'z'), coalesce(NULL,Name), iif(0,1,0,2,3), "
      "likely(Score), likelihood(Score,0.25) FROM Items",
      catalog);

  const auto& minimum = std::get<BoundScalarCallExpression>(ResultExpression(select, 0).payload);
  EXPECT_EQ("min", FunctionName(select, minimum.function));
  EXPECT_EQ("NOCASE", CollationName(select, minimum.collation));
  EXPECT_TRUE(select.functions()[minimum.function.value()].deterministic);

  EXPECT_TRUE(std::holds_alternative<BoundCoalesceExpression>(ResultExpression(select, 1).payload));
  const auto& conditional =
      std::get<BoundConditionalExpression>(ResultExpression(select, 2).payload);
  EXPECT_EQ(5U, conditional.arguments.size());

  const auto& likely = std::get<BoundLikelihoodExpression>(ResultExpression(select, 3).payload);
  ASSERT_TRUE(likely.probability.has_value());
  EXPECT_DOUBLE_EQ(0.9375, *likely.probability);
  const auto& likelihood = std::get<BoundLikelihoodExpression>(ResultExpression(select, 4).payload);
  ASSERT_TRUE(likelihood.probability.has_value());
  EXPECT_DOUBLE_EQ(0.25, *likelihood.probability);
  EXPECT_EQ(TypeAffinity::None, ResultExpression(select, 3).properties.affinity);
  EXPECT_FALSE(ResultExpression(select, 3).properties.collation.has_value());
  EXPECT_EQ(TypeAffinity::None, ResultExpression(select, 4).properties.affinity);
  EXPECT_FALSE(ResultExpression(select, 4).properties.collation.has_value());

  const BoundSelect hint_comparisons =
      BindOrThrow("SELECT likely(Name)='x', likely(Name COLLATE NOCASE)='x' FROM Items", catalog);
  const auto& natural_hint =
      std::get<BoundComparisonExpression>(ResultExpression(hint_comparisons, 0).payload);
  const auto& explicit_hint =
      std::get<BoundComparisonExpression>(ResultExpression(hint_comparisons, 1).payload);
  EXPECT_EQ(TypeAffinity::None, natural_hint.affinity);
  EXPECT_EQ("BINARY", CollationName(hint_comparisons, natural_hint.collation));
  EXPECT_EQ("NOCASE", CollationName(hint_comparisons, explicit_hint.collation));
  const BoundExpression& explicit_likelihood = hint_comparisons.expression(explicit_hint.left);
  EXPECT_EQ(TypeAffinity::None, explicit_likelihood.properties.affinity);
  EXPECT_TRUE(explicit_likelihood.properties.has_explicit_collation);

  const BoundSelect parenthesized_probability =
      BindOrThrow("SELECT likelihood(Score,((0.5))) FROM Items", catalog);
  const auto& parenthesized =
      std::get<BoundLikelihoodExpression>(ResultExpression(parenthesized_probability, 0).payload);
  ASSERT_TRUE(parenthesized.probability.has_value());
  EXPECT_DOUBLE_EQ(0.5, *parenthesized.probability);

  constexpr std::array<ScalarFunction, 1> kOverrideFunctions{
      ScalarFunction{"coalesce", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, StubScalar},
  };
  const FunctionRegistry registry{kOverrideFunctions};
  const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  const BoundSelect overridden =
      BindOrThrow("SELECT coalesce(NULL,1)", catalog, BindEnvironment{registry, collations, 42});
  EXPECT_EQ(42U, overridden.registration_generation());
  const auto& call = std::get<BoundScalarCallExpression>(ResultExpression(overridden, 0).payload);
  EXPECT_EQ("coalesce", FunctionName(overridden, call.function));

  ExpectBindError("SELECT abs()", catalog, BindErrorCode::WrongFunctionArity,
                  "wrong number of arguments to function abs()");
  ExpectBindError("SELECT unknown(1)", catalog, BindErrorCode::NoSuchFunction,
                  "no such function: unknown");
  ExpectBindError("SELECT likelihood(1,1)", catalog, BindErrorCode::InvalidLiteral,
                  "second argument to likelihood() must be a constant between 0.0 and 1.0");
  ExpectBindError("SELECT likelihood(1,(+0.5))", catalog, BindErrorCode::InvalidLiteral,
                  "second argument to likelihood() must be a constant between 0.0 and 1.0");
}

TEST(Binder, PreservesFunctionErrorDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  constexpr std::size_t wrapper_depth = kMaximumParserRecursionDepth - 2U;
  for (const bool values : {false, true}) {
    SCOPED_TRACE(values);
    for (const bool wrong_arity : {false, true}) {
      SCOPED_TRACE(wrong_arity);
      std::string sql = values ? "VALUES(0),(iif(" : "SELECT iif(";
      for (std::size_t depth = 0; depth < wrapper_depth; ++depth) {
        sql += wrong_arity ? "likely(" : "no_such_function(";
      }
      sql += "?1";
      for (std::size_t depth = 0; depth < wrapper_depth; ++depth) {
        sql += wrong_arity ? ",0)" : ")";
      }
      sql += values ? ",7,8))" : ",7,8)";
      ExpectBindError(
          sql, catalog,
          wrong_arity ? BindErrorCode::WrongFunctionArity : BindErrorCode::NoSuchFunction,
          wrong_arity ? "wrong number of arguments to function likely()"
                      : "no such function: no_such_function");
    }
  }
}

TEST(Binder, PreservesMixedFunctionAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view function : {"iif", "abs", "coalesce"}) {
    SCOPED_TRACE(function);
    for (const bool values : {false, true}) {
      SCOPED_TRACE(values);
      std::string sql = values ? "VALUES(0),(" : "SELECT ";
      for (std::size_t depth = 0; depth < 500U; ++depth) {
        sql += std::string{function} + '(';
      }
      sql += "?1";
      for (std::size_t depth = 0; depth < 480U; ++depth) {
        sql += "+0";
      }
      for (std::size_t depth = 0; depth < 500U; ++depth) {
        sql += function == "iif" ? ",1,0)" : function == "coalesce" ? ",NULL)" : ")";
      }
      if (values) {
        sql += ')';
      }
      const BoundSelect bound = BindOrThrow(sql, catalog);
      EXPECT_EQ(1U, bound.result_columns().size());
    }
  }
}

TEST(Binder, ReportsNestedAggregateErrorsWithinTheExistingDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  std::string sql = "SELECT ";
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    sql += "sum(";
  }
  sql += "?1";
  for (std::size_t depth = 0; depth < 480U; ++depth) {
    sql += "+0";
  }
  sql.append(500U, ')');
  ExpectBindError(sql, catalog, BindErrorCode::AggregateMisuse,
                  "misuse of aggregate function sum()");
}

[[nodiscard]] std::string DeepInspectionExpression(std::string_view leaf) {
  std::string expression;
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    expression += "abs(";
  }
  expression += leaf;
  for (std::size_t depth = 0; depth < 480U; ++depth) {
    expression += "+0";
  }
  expression.append(500U, ')');
  return expression;
}

TEST(Binder, PreservesDeepMembershipConstantClassificationOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const bool constant : {true, false}) {
    SCOPED_TRACE(constant);
    const std::string expression = DeepInspectionExpression(constant ? "?1" : "Score");
    const BoundSelect bound =
        BindOrThrow("SELECT ?1 IN (" + expression + ",0) FROM Items", catalog);
    const auto& membership = std::get<BoundInExpression>(ResultExpression(bound, 0).payload);
    EXPECT_EQ(constant, membership.rhs_is_constant);
  }
}

TEST(Binder, PreservesDeepOrderingEquivalenceOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const std::string expression = DeepInspectionExpression("?1");
  for (const bool compound : {false, true}) {
    SCOPED_TRACE(compound);
    const std::string prefix = "SELECT " + expression + (compound ? " UNION ALL SELECT 0" : "");
    const BoundSelect bound = BindOrThrow(prefix + " ORDER BY " + expression, catalog);
    ASSERT_EQ(1U, bound.order_by().size());
    EXPECT_EQ(std::optional<std::size_t>{0}, bound.order_by().front().result_column);
  }
  const BoundSelect different =
      BindOrThrow("SELECT " + expression + " ORDER BY " + DeepInspectionExpression("?2"), catalog);
  ASSERT_EQ(1U, different.order_by().size());
  EXPECT_FALSE(different.order_by().front().result_column.has_value());
}

TEST(Binder, PreservesDeepAggregateInvocationEquivalenceOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const std::string expression = DeepInspectionExpression("?1");
  const BoundSelect bound =
      BindOrThrow("SELECT group_concat(" + expression + " ORDER BY " + expression +
                      "),group_concat(" + expression + " ORDER BY " + expression + ") FROM Items",
                  catalog);
  ASSERT_EQ(1U, bound.aggregate_invocations().size());
  EXPECT_TRUE(bound.aggregate_invocations().front().argument_reuses_single_order_key);
}

TEST(Binder, PreservesDeepGroupedConstantInspectionOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const bool constant : {true, false}) {
    SCOPED_TRACE(constant);
    const BoundSelect bound = BindOrThrow("SELECT count() FROM Items GROUP BY ?1 HAVING " +
                                              DeepInspectionExpression(constant ? "?1" : "Id"),
                                          catalog);
    const auto& core = std::get<BoundSelectCore>(bound.query_cores().front());
    EXPECT_EQ(constant, core.where.has_value());
  }
}

TEST(Binder, ReparentsDeepOuterAggregateQueryArgumentsOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  std::string argument = "o.Id+(SELECT 1)";
  for (std::size_t depth = 0; depth < 240U; ++depth) {
    argument += "+0";
  }
  for (std::size_t depth = 0; depth < 240U; ++depth) {
    argument = "abs(" + argument + ')';
  }
  const BoundSelect bound =
      BindOrThrow("SELECT (SELECT sum(" + argument + ")) FROM Items o", catalog);
  ASSERT_EQ(1U, bound.aggregate_invocations().size());
  EXPECT_EQ(BoundQueryId{0}, bound.aggregate_invocations().front().owner);
  ASSERT_EQ(3U, bound.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, bound.query(BoundQueryId{2}).parent);
  ExpectBindError(
      "SELECT (SELECT sum(" + DeepInspectionExpression("o.Id+(SELECT 1)") + ")) FROM Items o",
      catalog, BindErrorCode::ExpressionDepthExceeded,
      "Expression tree is too large (maximum depth 1000)");
}

TEST(Binder, PreservesDeepQueryAliasCopiesAndTypedErrorsOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const std::string expression = DeepInspectionExpression("(SELECT ?1)");
  const BoundSelect bound =
      BindOrThrow("SELECT " + expression + " AS x FROM Items WHERE x>0", catalog);
  EXPECT_EQ(3U, bound.query_count());
  ExpectBindError("SELECT " + DeepInspectionExpression("(SELECT 1,2)") +
                      " AS x "
                      "FROM Items WHERE x>0",
                  catalog, BindErrorCode::ColumnCountMismatch,
                  "sub-select returns 2 columns - expected 1");
}

TEST(Binder, PreservesDeepOrdinalAndCollatedAliasReferencesOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect ordinal =
      BindOrThrow("SELECT ?1 AS x ORDER BY " + std::string(500U, '+') + '1', catalog);
  ASSERT_EQ(1U, ordinal.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{0}, ordinal.order_by().front().result_column);
  std::string sql = "SELECT ?1 AS x ORDER BY x";
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    sql += " COLLATE BINARY";
  }
  const BoundSelect collated = BindOrThrow(sql, catalog);
  ASSERT_EQ(1U, collated.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{0}, collated.order_by().front().result_column);
  EXPECT_TRUE(collated.order_by().front().explicit_collation);
}

TEST(Binder, EnforcesAggregateClauseLegality) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  ExpectBindError("SELECT Name FROM Items HAVING count()", catalog,
                  BindErrorCode::HavingWithoutAggregate, "HAVING clause on a non-aggregate query");
  ExpectBindError("SELECT Name FROM Items ORDER BY count()", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function count()");
  ExpectBindError("SELECT count() FROM Items WHERE count()", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function count()");
  ExpectBindError("SELECT count() FROM Items WHERE sum(missing)", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");
  ExpectBindError("SELECT count() AS total FROM Items WHERE total", catalog,
                  BindErrorCode::AggregateMisuse,
                  "misuse of aggregate function through result alias");
  ExpectBindError("SELECT count() FROM Items GROUP BY count()", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
  ExpectBindError("SELECT sum(count()) FROM Items", catalog, BindErrorCode::AggregateMisuse,
                  "misuse of aggregate function count()");
}

TEST(Binder, BindsAggregateModifiersAndPreservesScalarModifierErrors) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect aggregate = BindOrThrow(
      "SELECT group_concat(DISTINCT Name ORDER BY Score DESC NULLS LAST) "
      "FILTER (WHERE Id>0) FROM Items",
      catalog);
  ASSERT_EQ(1U, aggregate.aggregate_invocations().size());
  const BoundAggregateInvocation& invocation = aggregate.aggregate_invocations().front();
  EXPECT_TRUE(invocation.distinct);
  ASSERT_EQ(1U, invocation.arguments.size());
  ASSERT_EQ(1U, invocation.order_by.size());
  EXPECT_EQ(SortOrder::Descending, invocation.order_by[0].order);
  EXPECT_EQ(BoundNullPlacement::Last, invocation.order_by[0].null_placement);
  ASSERT_TRUE(invocation.filter.has_value());

  const BoundSelect zero_order = BindOrThrow("SELECT count(ORDER BY missing) FROM Items", catalog);
  EXPECT_TRUE(zero_order.aggregate_invocations().front().order_by.empty());

  const BoundSelect scalar_distinct =
      BindOrThrow("SELECT min(DISTINCT Score,Id) FROM Items", catalog);
  EXPECT_TRUE(std::holds_alternative<BoundScalarCallExpression>(
      ResultExpression(scalar_distinct, 0).payload));

  ExpectBindError("SELECT abs(1) FILTER (WHERE missing)", catalog, BindErrorCode::AggregateMisuse,
                  "FILTER may not be used with non-aggregate abs()");
  ExpectBindError("SELECT abs(1 ORDER BY missing)", catalog, BindErrorCode::AggregateMisuse,
                  "ORDER BY may not be used with non-aggregate abs()");
  ExpectBindError("SELECT coalesce(1,2 ORDER BY missing)", catalog, BindErrorCode::AggregateMisuse,
                  "ORDER BY may not be used with non-aggregate coalesce()");
  ExpectBindError("SELECT iif(1,2) FILTER (WHERE missing)", catalog, BindErrorCode::AggregateMisuse,
                  "FILTER may not be used with non-aggregate iif()");
  ExpectBindError("SELECT abs(ORDER BY missing)", catalog, BindErrorCode::WrongFunctionArity,
                  "wrong number of arguments to function abs()");
  ExpectBindError("SELECT likely(*)", catalog, BindErrorCode::WrongFunctionArity,
                  "wrong number of arguments to function likely()");
  ExpectBindError("SELECT count(DISTINCT) FROM Items", catalog, BindErrorCode::WrongFunctionArity,
                  "DISTINCT aggregates must have exactly one argument");
  ExpectBindError("SELECT count(DISTINCT) FILTER (WHERE missing) FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");
  ExpectBindError("SELECT group_concat(Name ORDER BY sum(Score)) FROM Items", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  ExpectBindError("SELECT sum(Score) FILTER (WHERE count()) FROM Items", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function count()");
}

TEST(Binder, PublishesAggregateArgumentOrderKeyReuse) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect reused =
      BindOrThrow("SELECT group_concat(Name ORDER BY Name) FROM Items", catalog);
  ASSERT_EQ(1U, reused.aggregate_invocations().size());
  EXPECT_TRUE(reused.aggregate_invocations().front().argument_reuses_single_order_key);

  const BoundSelect rowid =
      BindOrThrow("SELECT group_concat(id ORDER BY _rowid_) FROM Items", catalog);
  ASSERT_EQ(1U, rowid.aggregate_invocations().size());
  EXPECT_TRUE(rowid.aggregate_invocations().front().argument_reuses_single_order_key);

  const BoundSelect different =
      BindOrThrow("SELECT group_concat(Name ORDER BY Score) FROM Items", catalog);
  ASSERT_EQ(1U, different.aggregate_invocations().size());
  EXPECT_FALSE(different.aggregate_invocations().front().argument_reuses_single_order_key);

  const BoundSelect multiple =
      BindOrThrow("SELECT group_concat(Name ORDER BY Name,Score) FROM Items", catalog);
  ASSERT_EQ(1U, multiple.aggregate_invocations().size());
  EXPECT_FALSE(multiple.aggregate_invocations().front().argument_reuses_single_order_key);
}

TEST(Binder, LetsArgumentErrorsReplaceProvisionalFunctionLookupErrors) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT unknown(missing)",
           "SELECT abs(missing,1)",
           "SELECT coalesce(missing)",
           "SELECT sum(missing,1)",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchColumn, "no such column: missing");
  }
}

TEST(Binder, BindsCoreAggregateInvocationsIntoOneProgram) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow("SELECT count(),sum(Score),min(Name) FROM Items", catalog);
  ASSERT_EQ(1U, select.query_cores().size());
  const auto& core = std::get<BoundSelectCore>(select.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  ASSERT_EQ(3U, core.aggregate->invocations.size());
  ASSERT_EQ(3U, select.aggregate_invocations().size());

  const auto count = std::get<BoundAggregateCallExpression>(
      select.expression(core.result_columns[0].expression).payload);
  const auto sum = std::get<BoundAggregateCallExpression>(
      select.expression(core.result_columns[1].expression).payload);
  const auto minimum = std::get<BoundAggregateCallExpression>(
      select.expression(core.result_columns[2].expression).payload);
  EXPECT_EQ(core.aggregate->invocations[0], count.invocation);
  EXPECT_EQ(core.aggregate->invocations[1], sum.invocation);
  EXPECT_EQ(core.aggregate->invocations[2], minimum.invocation);

  ASSERT_EQ(3U, select.aggregate_functions().size());
  EXPECT_EQ("count", select.aggregate_functions()[0].name);
  EXPECT_EQ("sum", select.aggregate_functions()[1].name);
  EXPECT_EQ("min", select.aggregate_functions()[2].name);
  EXPECT_EQ(BoundAggregateExtremumKind::Minimum, select.aggregate_functions()[2].extremum);
}

TEST(Binder, ResolvesEveryCoreAggregateArityAndCountStar) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT count(),count(*),count(Name),sum(Score),total(Score),avg(Score),"
      "min(Name),max(Name),group_concat(Name),group_concat(Name,','),"
      "string_agg(Name,',') FROM Items",
      catalog);
  const auto& core = std::get<BoundSelectCore>(select.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  EXPECT_EQ(10U, core.aggregate->invocations.size());
  EXPECT_EQ(std::get<BoundAggregateCallExpression>(ResultExpression(select, 0).payload).invocation,
            std::get<BoundAggregateCallExpression>(ResultExpression(select, 1).payload).invocation);

  ExpectBindError("SELECT sum(*) FROM Items", catalog, BindErrorCode::WrongFunctionArity,
                  "wrong number of arguments to function sum()");
  ExpectBindError("SELECT string_agg(Name) FROM Items", catalog, BindErrorCode::WrongFunctionArity,
                  "wrong number of arguments to function string_agg()");
}

TEST(Binder, BindsAggregateClausesAliasesOrdinalsAndMetadata) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT Name AS label,sum(Score) AS total FROM Items "
      "WHERE Score>0 GROUP BY 1 COLLATE NOCASE "
      "HAVING total>0 ORDER BY sum(Score)",
      catalog);
  const auto& core = std::get<BoundSelectCore>(select.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  ASSERT_EQ(1U, core.aggregate->invocations.size());
  ASSERT_EQ(1U, core.aggregate->group_by.size());
  ASSERT_TRUE(core.aggregate->having.has_value());

  const BoundGroupingTerm& grouping = core.aggregate->group_by.front();
  EXPECT_EQ(std::optional<std::size_t>{0}, grouping.result_column);
  EXPECT_EQ("NOCASE", CollationName(select, grouping.collation));
  const auto* grouping_alias =
      std::get_if<BoundCollateExpression>(&select.expression(grouping.expression).payload);
  ASSERT_NE(nullptr, grouping_alias);
  EXPECT_TRUE(std::holds_alternative<BoundAliasReferenceExpression>(
      select.expression(grouping_alias->operand).payload));

  ASSERT_EQ(1U, select.aggregate_invocations().size());
  const BoundAggregateInvocation& invocation = select.aggregate_invocations().front();
  EXPECT_EQ("sum", select.aggregate_functions()[invocation.function.value()].name);
  ASSERT_EQ(1U, invocation.arguments.size());
  EXPECT_FALSE(invocation.distinct);
  EXPECT_TRUE(invocation.order_by.empty());
  EXPECT_FALSE(invocation.filter.has_value());

  ASSERT_EQ(1U, select.order_by().size());
  const auto order_call = std::get<BoundAggregateCallExpression>(
      select.expression(select.order_by()[0].expression).payload);
  EXPECT_EQ(invocation.function,
            select.aggregate_invocations()[order_call.invocation.value()].function);

  const BoundResultColumn& aggregate_result = core.result_columns[1];
  EXPECT_EQ(TypeAffinity::None, aggregate_result.affinity);
  EXPECT_FALSE(aggregate_result.declared_type.has_value());
  EXPECT_EQ("total", aggregate_result.name);
}

TEST(Binder, SeparatesAggregateInvocationAndResultCollations) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect sum = BindOrThrow("SELECT sum(Score COLLATE unavailable) FROM Items", catalog);
  ASSERT_EQ(1U, sum.aggregate_invocations().size());
  EXPECT_EQ("BINARY", CollationName(sum, sum.aggregate_invocations().front().collation));
  const BoundExpressionProperties& properties = ResultExpression(sum, 0).properties;
  ASSERT_TRUE(properties.collation.has_value());
  EXPECT_EQ("unavailable", CollationName(sum, *properties.collation));
  EXPECT_TRUE(properties.has_explicit_collation);
  EXPECT_TRUE(properties.contains_aggregate);

  ExpectBindError("SELECT sum(DISTINCT Score COLLATE unavailable) FROM Items", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: unavailable");
  ExpectBindError("SELECT min(Score COLLATE unavailable) FROM Items", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: unavailable");
}

TEST(Binder, DeduplicatesAggregateInvocationsInClauseOrderPerCore) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT sum(Score),sum(Score) FROM Items "
      "HAVING min(Name) IS NOT NULL ORDER BY max(Id),sum(Score)",
      catalog);
  const auto& core = std::get<BoundSelectCore>(select.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  ASSERT_EQ(3U, core.aggregate->invocations.size());
  ASSERT_EQ(3U, select.aggregate_invocations().size());

  const auto first_sum =
      std::get<BoundAggregateCallExpression>(ResultExpression(select, 0).payload);
  const auto second_sum =
      std::get<BoundAggregateCallExpression>(ResultExpression(select, 1).payload);
  EXPECT_EQ(first_sum.invocation, second_sum.invocation);
  EXPECT_EQ("sum", select
                       .aggregate_functions()
                           [select.aggregate_invocations()[core.aggregate->invocations[0].value()]
                                .function.value()]
                       .name);
  EXPECT_EQ("max", select
                       .aggregate_functions()
                           [select.aggregate_invocations()[core.aggregate->invocations[1].value()]
                                .function.value()]
                       .name);
  EXPECT_EQ("min", select
                       .aggregate_functions()
                           [select.aggregate_invocations()[core.aggregate->invocations[2].value()]
                                .function.value()]
                       .name);

  const BoundSelect compound =
      BindOrThrow("SELECT sum(Score) FROM Items UNION ALL SELECT sum(Score) FROM Items", catalog);
  ASSERT_EQ(2U, compound.query_cores().size());
  ASSERT_EQ(2U, compound.aggregate_invocations().size());
  const auto& left = std::get<BoundSelectCore>(compound.query_cores()[0]);
  const auto& right = std::get<BoundSelectCore>(compound.query_cores()[1]);
  ASSERT_TRUE(left.aggregate.has_value());
  ASSERT_TRUE(right.aggregate.has_value());
  EXPECT_NE(left.aggregate->invocations[0], right.aggregate->invocations[0]);

  const BoundSelect compound_order = BindOrThrow(
      "SELECT sum(Score) FROM Items UNION ALL "
      "SELECT sum(Score) FROM Items ORDER BY sum(Score)",
      catalog);
  EXPECT_EQ(2U, compound_order.aggregate_invocations().size());
  EXPECT_EQ(1U, compound_order.aggregate_functions().size());
  ASSERT_EQ(1U, compound_order.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{0}, compound_order.order_by()[0].result_column);
  for (const BoundQueryCore& candidate : compound_order.query_cores()) {
    const auto& ordered_core = std::get<BoundSelectCore>(candidate);
    ASSERT_TRUE(ordered_core.aggregate.has_value());
    EXPECT_EQ(1U, ordered_core.aggregate->having_invocation_begin);
  }
  ExpectBindError(
      "SELECT sum(Score) FROM Items UNION ALL "
      "SELECT sum(Score) FROM Items ORDER BY sum(Id)",
      catalog, BindErrorCode::CompoundOrderByTerm,
      "1 ORDER BY term does not match any column in the result set");

  ExpectBindError("SELECT sum(Score),max(Id) FROM Items", catalog,
                  BindErrorCode::AggregateTermLimitExceeded, "too many aggregate terms",
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 1});
}

TEST(Binder, CanonicalizesIntegerPrimaryKeyAliasesForAggregateIdentity) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect deduplicated = BindOrThrow("SELECT sum(Id),sum(_rowid_) FROM Items", catalog);
  const auto& deduplicated_core = std::get<BoundSelectCore>(deduplicated.query_cores().front());
  ASSERT_TRUE(deduplicated_core.aggregate.has_value());
  ASSERT_EQ(1U, deduplicated_core.aggregate->invocations.size());
  const auto id_sum =
      std::get<BoundAggregateCallExpression>(ResultExpression(deduplicated, 0).payload);
  const auto rowid_sum =
      std::get<BoundAggregateCallExpression>(ResultExpression(deduplicated, 1).payload);
  EXPECT_EQ(id_sum.invocation, rowid_sum.invocation);

  const BoundSelect grouped =
      BindOrThrow("SELECT Id,count() FROM Items GROUP BY _rowid_ HAVING Id=1", catalog,
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 1});
  const auto& grouped_core = std::get<BoundSelectCore>(grouped.query_cores().front());
  ASSERT_TRUE(grouped_core.aggregate.has_value());
  ASSERT_TRUE(grouped_core.aggregate->having.has_value());
  EXPECT_EQ(1, std::get<BoundLiteralExpression>(
                   grouped.expression(*grouped_core.aggregate->having).payload)
                   .value.integer_value());
  EXPECT_TRUE(grouped_core.where.has_value());

  const CatalogSnapshotPtr collated_catalog = CollatedRowIdCatalog();
  const BoundSelect minimum =
      BindOrThrow("SELECT min(Id),min(_rowid_) FROM Items", collated_catalog);
  const auto& minimum_core = std::get<BoundSelectCore>(minimum.query_cores().front());
  ASSERT_TRUE(minimum_core.aggregate.has_value());
  ASSERT_EQ(1U, minimum_core.aggregate->invocations.size());
  EXPECT_EQ("BINARY", CollationName(minimum, minimum.aggregate_invocations().front().collation));

  const BoundSelect distinct =
      BindOrThrow("SELECT count(DISTINCT Id),count(DISTINCT _rowid_) FROM Items", collated_catalog,
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 1});
  const auto& distinct_core = std::get<BoundSelectCore>(distinct.query_cores().front());
  ASSERT_TRUE(distinct_core.aggregate.has_value());
  EXPECT_EQ(1U, distinct_core.aggregate->invocations.size());

  const BoundSelect explicit_collation =
      BindOrThrow("SELECT min(Id COLLATE NOCASE),min(_rowid_) FROM Items", collated_catalog);
  const auto& explicit_core = std::get<BoundSelectCore>(explicit_collation.query_cores().front());
  ASSERT_TRUE(explicit_core.aggregate.has_value());
  ASSERT_EQ(2U, explicit_core.aggregate->invocations.size());
  EXPECT_EQ("NOCASE", CollationName(explicit_collation,
                                    explicit_collation.aggregate_invocations()[0].collation));
  EXPECT_EQ("BINARY", CollationName(explicit_collation,
                                    explicit_collation.aggregate_invocations()[1].collation));
}

TEST(Binder, ResolvesGroupByOrdinalsAndRightmostResultMatches) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BoundSelect ordinal =
      BindOrThrow("SELECT Name,Name,count() FROM Items GROUP BY 1", catalog);
  const auto& ordinal_core = std::get<BoundSelectCore>(ordinal.query_cores().front());
  ASSERT_TRUE(ordinal_core.aggregate.has_value());
  ASSERT_EQ(1U, ordinal_core.aggregate->group_by.size());
  EXPECT_EQ(std::optional<std::size_t>{0}, ordinal_core.aggregate->group_by[0].result_column);
  EXPECT_TRUE(ordinal_core.aggregate->group_by[0].ordinal_reference);

  const BoundSelect ordinary =
      BindOrThrow("SELECT Name,Name,count() FROM Items GROUP BY Name", catalog);
  const auto& ordinary_core = std::get<BoundSelectCore>(ordinary.query_cores().front());
  ASSERT_TRUE(ordinary_core.aggregate.has_value());
  EXPECT_EQ(std::optional<std::size_t>{1}, ordinary_core.aggregate->group_by[0].result_column);
  EXPECT_FALSE(ordinary_core.aggregate->group_by[0].ordinal_reference);

  const BoundSelect collated =
      BindOrThrow("SELECT Name,count() FROM Items GROUP BY 1 COLLATE NOCASE", catalog);
  const auto& collated_core = std::get<BoundSelectCore>(collated.query_cores().front());
  ASSERT_TRUE(collated_core.aggregate.has_value());
  EXPECT_EQ(std::optional<std::size_t>{0}, collated_core.aggregate->group_by[0].result_column);
  EXPECT_TRUE(collated_core.aggregate->group_by[0].ordinal_reference);
  EXPECT_EQ("NOCASE", CollationName(collated, collated_core.aggregate->group_by[0].collation));

  const BoundSelect large =
      BindOrThrow("SELECT Name,count() FROM Items GROUP BY 2147483648", catalog);
  const auto& large_core = std::get<BoundSelectCore>(large.query_cores().front());
  ASSERT_TRUE(large_core.aggregate.has_value());
  EXPECT_FALSE(large_core.aggregate->group_by[0].result_column.has_value());
  EXPECT_FALSE(large_core.aggregate->group_by[0].ordinal_reference);

  ExpectBindError("SELECT Name,count() FROM Items GROUP BY 0", catalog,
                  BindErrorCode::GroupByTermOutOfRange,
                  "1 GROUP BY term out of range - should be between 1 and 2");
  ExpectBindError("SELECT Name,count() FROM Items GROUP BY -1", catalog,
                  BindErrorCode::GroupByTermOutOfRange,
                  "1 GROUP BY term out of range - should be between 1 and 2");
  ExpectBindError("SELECT sum(Score),count() FROM Items GROUP BY 1", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
}

TEST(Binder, GivesSourceColumnsPrecedenceOverAggregateAliases) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select =
      BindOrThrow("SELECT Id AS Score,count() FROM Items GROUP BY Score HAVING Score>0", catalog);
  const auto& core = std::get<BoundSelectCore>(select.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  const auto* grouping = std::get_if<BoundColumnExpression>(
      &select.expression(core.aggregate->group_by[0].expression).payload);
  ASSERT_NE(nullptr, grouping);
  EXPECT_EQ(BoundSourceColumnId{2}, grouping->column);

  ASSERT_TRUE(core.aggregate->having.has_value());
  EXPECT_EQ(1, std::get<BoundLiteralExpression>(select.expression(*core.aggregate->having).payload)
                   .value.integer_value());
  ASSERT_TRUE(core.where.has_value());
  const auto& comparison =
      std::get<BoundComparisonExpression>(select.expression(*core.where).payload);
  const auto* having_column =
      std::get_if<BoundColumnExpression>(&select.expression(comparison.left).payload);
  ASSERT_NE(nullptr, having_column);
  EXPECT_EQ(BoundSourceColumnId{2}, having_column->column);
}

TEST(Binder, TransfersEligibleHavingLeavesAndPublishesAggregateLeafSets) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BoundSelect transferred = BindOrThrow(
      "SELECT Id,count() FROM Items WHERE Id>0 "
      "GROUP BY Id HAVING Id=1 AND 1",
      catalog);
  const auto& transferred_core = std::get<BoundSelectCore>(transferred.query_cores().front());
  ASSERT_TRUE(transferred_core.aggregate.has_value());
  ASSERT_TRUE(transferred_core.aggregate->having.has_value());
  const auto& retained = std::get<BoundBinaryExpression>(
      transferred.expression(*transferred_core.aggregate->having).payload);
  EXPECT_EQ(BoundBinaryOperation::LogicalAnd, retained.operation);
  EXPECT_EQ(1, std::get<BoundLiteralExpression>(transferred.expression(retained.left).payload)
                   .value.integer_value());
  EXPECT_EQ(1, std::get<BoundLiteralExpression>(transferred.expression(retained.right).payload)
                   .value.integer_value());
  EXPECT_TRUE(transferred_core.where.has_value());
  ASSERT_EQ(1U, transferred_core.aggregate->source_leaves.size());
  ASSERT_EQ(1U, transferred_core.aggregate->representative_leaves.size());
  const auto* source = std::get_if<BoundColumnExpression>(
      &transferred.expression(transferred_core.aggregate->source_leaves[0]).payload);
  const auto* representative = std::get_if<BoundColumnExpression>(
      &transferred.expression(transferred_core.aggregate->representative_leaves[0]).payload);
  ASSERT_NE(nullptr, source);
  ASSERT_NE(nullptr, representative);
  EXPECT_EQ(BoundSourceColumnId{0}, source->column);
  EXPECT_EQ(BoundSourceColumnId{0}, representative->column);

  const BoundSelect collated = BindOrThrow(
      "SELECT Name,count() FROM Items "
      "GROUP BY Name COLLATE NOCASE HAVING Name='x' AND 1",
      catalog);
  const auto& collated_core = std::get<BoundSelectCore>(collated.query_cores().front());
  ASSERT_TRUE(collated_core.aggregate.has_value());
  ASSERT_TRUE(collated_core.aggregate->having.has_value());
  EXPECT_TRUE(collated_core.where.has_value());

  const BoundSelect always_false =
      BindOrThrow("SELECT Name,count() FROM Items GROUP BY Name HAVING 0", catalog);
  const auto& false_core = std::get<BoundSelectCore>(always_false.query_cores().front());
  ASSERT_TRUE(false_core.aggregate.has_value());
  EXPECT_TRUE(false_core.aggregate->having.has_value());

  const BoundSelect aggregate =
      BindOrThrow("SELECT Name,count() FROM Items GROUP BY Name HAVING count()>0", catalog);
  const auto& aggregate_core = std::get<BoundSelectCore>(aggregate.query_cores().front());
  ASSERT_TRUE(aggregate_core.aggregate.has_value());
  EXPECT_TRUE(aggregate_core.aggregate->having.has_value());
}

TEST(Binder, SeparatesAggregateSourceAndRepresentativeLeaves) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const BoundSelect ordered = BindOrThrow(
      "SELECT Name,group_concat(Score ORDER BY Id) FILTER (WHERE Score>0) "
      "FROM Items GROUP BY Name",
      catalog);
  const auto& ordered_core = std::get<BoundSelectCore>(ordered.query_cores().front());
  ASSERT_TRUE(ordered_core.aggregate.has_value());
  EXPECT_EQ(3U, ordered_core.aggregate->source_leaves.size());
  ASSERT_EQ(1U, ordered_core.aggregate->representative_leaves.size());

  const BoundSelect minimum = BindOrThrow("SELECT Name,min(Score ORDER BY Id) FROM Items", catalog);
  const auto& minimum_core = std::get<BoundSelectCore>(minimum.query_cores().front());
  ASSERT_TRUE(minimum_core.aggregate.has_value());
  ASSERT_EQ(1U, minimum_core.aggregate->source_leaves.size());
  const auto* source = std::get_if<BoundColumnExpression>(
      &minimum.expression(minimum_core.aggregate->source_leaves[0]).payload);
  ASSERT_NE(nullptr, source);
  EXPECT_EQ(BoundSourceColumnId{2}, source->column);
  ASSERT_EQ(1U, minimum_core.aggregate->representative_leaves.size());

  ExpectBindError("SELECT Id,sum(Score) FROM Items GROUP BY Name", catalog,
                  BindErrorCode::AggregateTermLimitExceeded, "too many aggregate terms",
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 2});
}

TEST(Binder, AssignsParametersInLexicalOrderAndRetainsFirstSpellings) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow("SELECT ?, ?5, :x, :x, @x, $x, ?2 LIMIT ?10, ?", catalog);

  ASSERT_EQ(11U, select.parameters().size());
  EXPECT_FALSE(select.parameters()[0].name.has_value());
  EXPECT_EQ(std::optional<std::string>{"?2"}, select.parameters()[1].name);
  EXPECT_FALSE(select.parameters()[2].name.has_value());
  EXPECT_FALSE(select.parameters()[3].name.has_value());
  EXPECT_EQ(std::optional<std::string>{"?5"}, select.parameters()[4].name);
  EXPECT_EQ(std::optional<std::string>{":x"}, select.parameters()[5].name);
  EXPECT_EQ(std::optional<std::string>{"@x"}, select.parameters()[6].name);
  EXPECT_EQ(std::optional<std::string>{"$x"}, select.parameters()[7].name);
  EXPECT_FALSE(select.parameters()[8].name.has_value());
  EXPECT_EQ(std::optional<std::string>{"?10"}, select.parameters()[9].name);
  EXPECT_FALSE(select.parameters()[10].name.has_value());

  ASSERT_NE(nullptr, select.limit());
  const auto& bound_limit =
      std::get<BoundParameterExpression>(select.expression(select.limit()->limit).payload);
  ASSERT_TRUE(select.limit()->offset.has_value());
  const auto& bound_offset =
      std::get<BoundParameterExpression>(select.expression(*select.limit()->offset).payload);
  EXPECT_EQ(BoundParameterId{10}, bound_limit.parameter);
  EXPECT_EQ(BoundParameterId{9}, bound_offset.parameter);

  const BoundSelect first_spelling = BindOrThrow("SELECT ?0001, ?1, ?2, ?0002", catalog);
  ASSERT_EQ(2U, first_spelling.parameters().size());
  EXPECT_EQ(std::optional<std::string>{"?0001"}, first_spelling.parameters()[0].name);
  EXPECT_EQ(std::optional<std::string>{"?2"}, first_spelling.parameters()[1].name);

  ExpectBindError("SELECT ?6", catalog, BindErrorCode::InvalidVariableNumber,
                  "variable number must be between ?1 and ?5", BindEnvironment::Core(),
                  BindOptions{.maximum_parameters = 5});
  ExpectBindError("SELECT ?,?,?,?,?,?", catalog, BindErrorCode::ParameterLimitExceeded,
                  "too many SQL variables", BindEnvironment::Core(),
                  BindOptions{.maximum_parameters = 5});
}

TEST(Binder, SharesCanonicalPositiveLiteralMaterialization) {
  const auto catalog = TestCatalog();
  struct IntegerCase {
    std::string_view token;
    std::int64_t value;
  };
  for (const auto& test : {
           IntegerCase{"0", 0},
           IntegerCase{"1_2", 12},
           IntegerCase{"9223372036854775807", std::numeric_limits<std::int64_t>::max()},
           IntegerCase{"0x8000000000000000", std::numeric_limits<std::int64_t>::min()},
           IntegerCase{"0x0000000000000000ffffffffffffffff", -1},
           IntegerCase{"0xdead_beef", 3'735'928'559},
       }) {
    SCOPED_TRACE(test.token);
    auto value = MaterializeBoundLiteral(
        {.kind = LiteralKind::Integer, .token = Utf8View{test.token}}, Span(0, test.token.size()));
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(SqlValueType::Integer, value->type());
    EXPECT_EQ(test.value, value->integer_value());
    const auto bound = BindOrThrow("SELECT " + std::string{test.token}, catalog);
    EXPECT_EQ(
        test.value,
        std::get<BoundLiteralExpression>(ResultExpression(bound, 0).payload).value.integer_value());
  }
  struct RealCase {
    LiteralKind kind;
    std::string_view token;
    std::uint64_t bits;
  };
  for (const auto& test : {
           RealCase{LiteralKind::Integer, "9223372036854775808", 0x43e0000000000000},
           RealCase{LiteralKind::Real, "0.0", 0},
           RealCase{LiteralKind::Real, "1_2.5e1", 0x405f400000000000},
           RealCase{LiteralKind::Real, "1e999", 0x7ff0000000000000},
           RealCase{LiteralKind::Real, "5e-324", 1},
       }) {
    SCOPED_TRACE(test.token);
    auto value = MaterializeBoundLiteral({.kind = test.kind, .token = Utf8View{test.token}},
                                         Span(0, test.token.size()));
    ASSERT_TRUE(value.has_value());
    ASSERT_TRUE(value->real_value().has_value());
    EXPECT_EQ(test.bits, std::bit_cast<std::uint64_t>(*value->real_value()));
  }
  auto text = MaterializeBoundLiteral({.kind = LiteralKind::String, .token = Utf8View{"'it''s'"}},
                                      Span(0, 7));
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ("it's", RequiredOptional(text->text_value()).bytes());
  auto blob = MaterializeBoundLiteral({.kind = LiteralKind::Blob, .token = Utf8View{"x'00cAfE'"}},
                                      Span(0, 9));
  ASSERT_TRUE(blob.has_value());
  const auto bytes = RequiredOptional(blob->blob_value());
  const std::array expected{std::byte{0}, std::byte{0xca}, std::byte{0xfe}};
  EXPECT_TRUE(std::ranges::equal(expected, bytes));
}

TEST(Binder, SharesCanonicalSignedLiteralMaterialization) {
  const auto minimum = MaterializeBoundLiteral(
      {.kind = LiteralKind::Integer, .token = Utf8View{"9223372036854775808"}}, Span(7, 26), true);
  ASSERT_TRUE(minimum.has_value());
  EXPECT_EQ(SqlValueType::Integer, minimum->type());
  EXPECT_EQ(std::numeric_limits<std::int64_t>::min(), minimum->integer_value());

  struct IntegerCase {
    std::string_view token;
    std::int64_t value;
  };
  for (const auto& test : {
           IntegerCase{"1_2", -12},
           IntegerCase{"0009_223_372_036_854_775_808", std::numeric_limits<std::int64_t>::min()},
           IntegerCase{"0xffffffffffffffff", 1},
       }) {
    SCOPED_TRACE(test.token);
    const auto value =
        MaterializeBoundLiteral({.kind = LiteralKind::Integer, .token = Utf8View{test.token}},
                                Span(0, test.token.size()), true);
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(test.value, value->integer_value());
  }
  struct RealCase {
    LiteralKind kind;
    std::string_view token;
    std::uint64_t bits;
  };
  for (const auto& test : {
           RealCase{LiteralKind::Integer, "9223372036854775809", 0xc3e0000000000000},
           RealCase{LiteralKind::Real, "0.0", 0x8000000000000000},
           RealCase{LiteralKind::Real, "5e-324", 0x8000000000000001},
           RealCase{LiteralKind::Real, "1_2.5e1", 0xc05f400000000000},
       }) {
    SCOPED_TRACE(test.token);
    const auto value = MaterializeBoundLiteral({.kind = test.kind, .token = Utf8View{test.token}},
                                               Span(0, test.token.size()), true);
    ASSERT_TRUE(value.has_value());
    ASSERT_TRUE(value->real_value().has_value());
    EXPECT_EQ(test.bits, std::bit_cast<std::uint64_t>(*value->real_value()));
  }
}

TEST(Binder, PreservesSignedLiteralValidationAndValueErrors) {
  struct InvalidCase {
    LiteralKind kind;
    std::string_view token;
  };
  for (const auto& test : {
           InvalidCase{LiteralKind::Integer, "9__223_372_036_854_775_808"},
           InvalidCase{LiteralKind::Real, "1"},
           InvalidCase{LiteralKind::String, "'5.0'"},
           InvalidCase{LiteralKind::Blob, "x'35'"},
       }) {
    SCOPED_TRACE(test.token);
    const auto value = MaterializeBoundLiteral({.kind = test.kind, .token = Utf8View{test.token}},
                                               Span(0, test.token.size()), true);
    ASSERT_FALSE(value.has_value());
    EXPECT_EQ(BindErrorCode::InternalInvariant, value.error().code);
    EXPECT_FALSE(value.error().value_requirement);
  }
  struct OverflowCase {
    std::string_view token;
    std::string_view detail;
  };
  for (const auto& test : {
           OverflowCase{"0x8000000000000000", "hex literal too big: -0x8000000000000000"},
           OverflowCase{"0x8000_0000_0000_0000", "hex literal too big: -0x8000000000000000"},
           OverflowCase{"0x1_0000_0000_0000_0000", "hex literal too big: -0x10000000000000000"},
       }) {
    SCOPED_TRACE(test.token);
    const auto span = Span(7, 7 + test.token.size());
    const auto value = MaterializeBoundLiteral(
        {.kind = LiteralKind::Integer, .token = Utf8View{test.token}}, span, true);
    ASSERT_FALSE(value.has_value());
    EXPECT_EQ(BindErrorCode::InvalidLiteral, value.error().code);
    EXPECT_EQ(ErrorCode::Generic, value.error().base_error_code());
    EXPECT_EQ(span, value.error().span);
    EXPECT_EQ(test.detail, value.error().detail);
    EXPECT_TRUE(value.error().value_requirement);
  }
}

TEST(Binder, RetainsNumericTokenProvenanceAcrossMaterializationAndOwnerMoves) {
  const auto catalog = TestCatalog();
  std::optional<BoundSelect> published;
  {
    std::string source =
        "SELECT 0x8000000000000000,9223372036854775808,1_0.00,-9223372036854775808";
    auto bound = BindSelectStatement(ParseTree(source), catalog);
    ASSERT_TRUE(bound.has_value());
    published.emplace(std::move(*bound));
    source.assign(source.size(), 'z');
  }
  BoundSelect moved = std::move(*published);
  published.reset();
  const std::array kinds{LiteralKind::Integer, LiteralKind::Integer, LiteralKind::Real};
  const std::array<std::string_view, 3> spellings{"0x8000000000000000", "9223372036854775808",
                                                  "1_0.00"};
  for (std::size_t index = 0; index < kinds.size(); ++index) {
    const auto& expression = ResultExpression(moved, index);
    const auto& literal = std::get<BoundLiteralExpression>(expression.payload);
    EXPECT_EQ(kinds[index], literal.numeric_token_kind);
    const auto token = Slice(moved.source(), expression.span);
    ASSERT_TRUE(token.has_value());
    EXPECT_EQ(spellings[index], token->bytes());
  }
  EXPECT_EQ(
      std::numeric_limits<std::int64_t>::min(),
      std::get<BoundLiteralExpression>(ResultExpression(moved, 0).payload).value.integer_value());
  EXPECT_EQ(SqlValueType::Real,
            std::get<BoundLiteralExpression>(ResultExpression(moved, 1).payload).value.type());
  EXPECT_EQ(SqlValueType::Real,
            std::get<BoundLiteralExpression>(ResultExpression(moved, 2).payload).value.type());
  EXPECT_FALSE(std::get<BoundLiteralExpression>(ResultExpression(moved, 3).payload)
                   .numeric_token_kind.has_value());
}

TEST(Binder, RetainsNumericProvenanceOnAliasesWithoutRetaggingGeneratedValues) {
  const auto catalog = TestCatalog();
  const auto bound = BindOrThrow(
      "SELECT 9223372036854775808 AS integer_token,9223372036854775808.0 AS real_token "
      "WHERE integer_token>real_token",
      catalog);
  std::size_t aliases = 0;
  for (const auto& expression : bound.expressions()) {
    const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
    if (alias == nullptr) {
      continue;
    }
    ASSERT_TRUE(alias->target == bound.result_columns()[0].expression ||
                alias->target == bound.result_columns()[1].expression);
    const auto expected = alias->target == bound.result_columns()[0].expression
                              ? LiteralKind::Integer
                              : LiteralKind::Real;
    const auto& literal = std::get<BoundLiteralExpression>(bound.expression(alias->target).payload);
    EXPECT_EQ(expected, literal.numeric_token_kind);
    EXPECT_EQ(SqlValueType::Real, literal.value.type());
    ++aliases;
  }
  EXPECT_EQ(2U, aliases);
  const auto generated = BindOrThrow(
      "SELECT TRUE,FALSE,NULL,'1',x'31',-9223372036854775808,0 AND missing_name", catalog);
  for (const auto& column : generated.result_columns()) {
    const auto& expression = generated.expression(column.expression);
    ASSERT_TRUE(std::holds_alternative<BoundLiteralExpression>(expression.payload));
    EXPECT_FALSE(
        std::get<BoundLiteralExpression>(expression.payload).numeric_token_kind.has_value());
  }
}

TEST(Binder, PreservesNumericTokenRangeAndParenthesizedResultName) {
  const auto bound = BindOrThrow("SELECT ((1_0.00))", TestCatalog());
  const auto& expression = ResultExpression(bound, 0);
  const auto& literal = std::get<BoundLiteralExpression>(expression.payload);
  EXPECT_EQ(LiteralKind::Real, literal.numeric_token_kind);
  EXPECT_EQ(Span(9, 15), expression.span);
  const auto token = Slice(bound.source(), expression.span);
  ASSERT_TRUE(token.has_value());
  EXPECT_EQ("1_0.00", token->bytes());
  EXPECT_EQ("((1_0.00))", bound.result_columns()[0].name);
  EXPECT_EQ(10.0, literal.value.real_value());
}

TEST(Binder, RejectsMalformedLiteralDescriptorsWithoutSuppressingValueErrors) {
  struct Case {
    LiteralKind kind;
    std::string_view token;
  };
  for (const auto& test : {
           Case{LiteralKind::Integer, ""},
           Case{LiteralKind::Integer, "word"},
           Case{LiteralKind::Integer, "1__0"},
           Case{LiteralKind::Null, "NULL"},
           Case{LiteralKind::True, "TRUE"},
           Case{LiteralKind::CurrentDate, "CURRENT_DATE"},
           Case{LiteralKind::Real, "1"},
           Case{LiteralKind::String, "'unterminated"},
           Case{LiteralKind::Blob, "x'0'"},
           Case{LiteralKind::Blob, "x'gg'"},
       }) {
    SCOPED_TRACE(test.token);
    const auto value = MaterializeBoundLiteral({.kind = test.kind, .token = Utf8View{test.token}},
                                               Span(0, test.token.size()));
    ASSERT_FALSE(value.has_value());
    EXPECT_EQ(BindErrorCode::InternalInvariant, value.error().code);
    EXPECT_FALSE(value.error().value_requirement);
  }
  const auto oversized = MaterializeBoundLiteral(
      {.kind = LiteralKind::Integer, .token = Utf8View{"0x10000000000000000"}}, Span(7, 26));
  ASSERT_FALSE(oversized.has_value());
  EXPECT_EQ(BindErrorCode::InvalidLiteral, oversized.error().code);
  EXPECT_EQ(ErrorCode::Generic, oversized.error().base_error_code());
  EXPECT_EQ(Span(7, 26), oversized.error().span);
  EXPECT_TRUE(oversized.error().value_requirement);
}

TEST(Binder, ReplaysValuesMetadataWithoutRebindingDirectOrderingValues) {
  const auto catalog = TestCatalog();
  const auto bound = BindOrThrow(
      "SELECT EXISTS(VALUES('a' COLLATE NOCASE),('b')) AS v FROM Items ORDER BY v,1,v", catalog);
  EXPECT_EQ(2U, bound.query_count());
  const auto source = BindSelectStatement(
      ParseTree("SELECT EXISTS(VALUES('a' COLLATE missing_collation),('b'))"), catalog);
  ASSERT_FALSE(source.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchCollation, source.error().code);
  EXPECT_FALSE(source.error().value_requirement);
  const auto value =
      BindSelectStatement(ParseTree("SELECT ('a' COLLATE missing_collation)='b'"), catalog);
  ASSERT_FALSE(value.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchCollation, value.error().code);
  EXPECT_TRUE(value.error().value_requirement);
}

TEST(Binder, PreservesBoundedIntegerFactsWithoutMaterializingUnusedTokens) {
  struct Case {
    std::string_view token;
    std::optional<std::int32_t> magnitude;
  };
  for (const auto& test : {
           Case{"0", 0},
           Case{"0_1", 1},
           Case{"1_0", 10},
           Case{"0x7fff_ffff", std::numeric_limits<std::int32_t>::max()},
           Case{"0x00000000000000000000000001", 1},
           Case{"0x80000000", std::nullopt},
           Case{"0x10000000000000000", std::nullopt},
           Case{"9223372036854775808", std::nullopt},
       }) {
    SCOPED_TRACE(test.token);
    const std::array expressions{
        BoundExpression{.payload = BoundLiteralTokenExpression{.kind = LiteralKind::Integer,
                                                               .token = Utf8View{test.token}}},
        BoundExpression{.payload = BoundUnaryExpression{.operation = BoundUnaryOperation::Negative,
                                                        .operand = BoundExpressionId{0}}},
    };
    EXPECT_EQ(test.magnitude,
              BoundExpressionIntegerLiteralValue(expressions, BoundExpressionId{0}));
    EXPECT_EQ(
        test.magnitude.has_value() ? std::optional<std::int32_t>{-*test.magnitude} : std::nullopt,
        BoundExpressionIntegerLiteralValue(expressions, BoundExpressionId{1}));
    EXPECT_EQ(test.magnitude == 1, BoundExpressionIsIntegerOne(expressions, BoundExpressionId{0}));
    EXPECT_FALSE(BoundExpressionContainsQuery(expressions, BoundExpressionId{1}, {}));
  }
  const BoundLiteralTokenExpression one{.token = Utf8View{"0_1"}};
  EXPECT_EQ(one, (BoundLiteralTokenExpression{.token = Utf8View{"0x0001"}}));
  EXPECT_NE(one,
            (BoundLiteralTokenExpression{.kind = LiteralKind::String, .token = Utf8View{"'1'"}}));
}

TEST(Binder, RetainsUnusedLiteralTokensInTheMovedImmutableSourceOwner) {
  const auto catalog = TestCatalog();
  std::optional<BoundSelect> published;
  {
    std::string sql =
        "SELECT EXISTS(SELECT 0x10000000000000000,1_2.5e1,'it''s',x'CAFE',"
        "TRUE,FALSE,\"Name\",\"missing\",?9 FROM Items WHERE id=?1)";
    auto tree = ParseTree(sql);
    auto result = BindSelectStatement(std::move(tree), catalog);
    ASSERT_TRUE(result.has_value());
    published.emplace(std::move(*result));
    sql.assign(sql.size(), 'z');
  }
  ASSERT_TRUE(published.has_value());
  const auto* source = published->source().bytes().data();
  BoundSelect moved = std::move(*published);
  published.reset();
  EXPECT_EQ(source, moved.source().bytes().data());
  EXPECT_EQ(9U, moved.parameters().size());
  std::size_t tokens = 0;
  for (const auto& expression : moved.expressions()) {
    const auto* token = std::get_if<BoundLiteralTokenExpression>(&expression.payload);
    if (token == nullptr) {
      continue;
    }
    const auto owned = Slice(moved.source(), expression.span);
    ASSERT_TRUE(owned.has_value());
    EXPECT_EQ(owned->bytes().data(), token->token.bytes().data());
    EXPECT_EQ(owned->bytes(), token->token.bytes());
    EXPECT_FALSE(token->token.empty());
    ++tokens;
  }
  EXPECT_EQ(5U, tokens);
  const auto& query = moved.query(BoundQueryId{1});
  ASSERT_EQ(9U, query.output_columns.size());
  EXPECT_TRUE(std::holds_alternative<BoundColumnExpression>(
      moved.expression(query.output_columns[4].expression).payload));
  const auto& boolean = std::get<BoundLiteralExpression>(
      moved.expression(query.output_columns[5].expression).payload);
  EXPECT_TRUE(boolean.boolean_keyword);
  EXPECT_EQ(0, boolean.value.integer_value());
  EXPECT_TRUE(std::holds_alternative<BoundColumnExpression>(
      moved.expression(query.output_columns[6].expression).payload));
  const auto rejected = BindSelectStatement(ParseTree("SELECT EXISTS(SELECT \"missing\")"), catalog,
                                            BindEnvironment::Core(),
                                            BindOptions{.enable_double_quoted_strings = false});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchColumn, rejected.error().code);
}

TEST(Binder, MaterializesPinnedLiteralBoundariesAndDqsFallback) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT NULL, 1_2, 0xffffffffffffffff, 9223372036854775808, "
      "-9223372036854775808, 1_2.5e1, 'it''s', x'CAFE', TRUE, FALSE, \"missing\"",
      catalog);

  ASSERT_EQ(11U, select.result_columns().size());
  EXPECT_EQ(SqlValueType::Null,
            std::get<BoundLiteralExpression>(ResultExpression(select, 0).payload).value.type());
  EXPECT_EQ(
      12,
      std::get<BoundLiteralExpression>(ResultExpression(select, 1).payload).value.integer_value());
  EXPECT_EQ(
      -1,
      std::get<BoundLiteralExpression>(ResultExpression(select, 2).payload).value.integer_value());
  EXPECT_EQ(SqlValueType::Real,
            std::get<BoundLiteralExpression>(ResultExpression(select, 3).payload).value.type());
  EXPECT_EQ(
      std::numeric_limits<std::int64_t>::min(),
      std::get<BoundLiteralExpression>(ResultExpression(select, 4).payload).value.integer_value());
  EXPECT_DOUBLE_EQ(125.0, std::get<BoundLiteralExpression>(ResultExpression(select, 5).payload)
                              .value.real_value()
                              .value_or(0.0));
  EXPECT_EQ(
      "it's",
      RequiredOptional(
          std::get<BoundLiteralExpression>(ResultExpression(select, 6).payload).value.text_value())
          .bytes());
  const ByteView blob = RequiredOptional(
      std::get<BoundLiteralExpression>(ResultExpression(select, 7).payload).value.blob_value());
  ASSERT_EQ(2U, blob.size());
  EXPECT_EQ(std::byte{0xca}, blob.data()[0]);
  EXPECT_EQ(std::byte{0xfe}, blob.data()[1]);
  EXPECT_EQ(
      1,
      std::get<BoundLiteralExpression>(ResultExpression(select, 8).payload).value.integer_value());
  EXPECT_EQ(
      0,
      std::get<BoundLiteralExpression>(ResultExpression(select, 9).payload).value.integer_value());
  EXPECT_EQ(
      "missing",
      RequiredOptional(
          std::get<BoundLiteralExpression>(ResultExpression(select, 10).payload).value.text_value())
          .bytes());
  EXPECT_EQ("\"missing\"", select.result_columns()[10].name);

  const BoundSelect signed_minimums = BindOrThrow(
      "SELECT -09223372036854775808, -09_223_372_036_854_775_808, "
      "-(9223372036854775808), -(+9223372036854775808), 0xdead_beef",
      catalog);
  for (std::size_t index = 0; index < 4U; ++index) {
    const auto& literal =
        std::get<BoundLiteralExpression>(ResultExpression(signed_minimums, index).payload);
    EXPECT_EQ(SqlValueType::Integer, literal.value.type());
    EXPECT_EQ(std::numeric_limits<std::int64_t>::min(), literal.value.integer_value());
  }
  EXPECT_EQ(3'735'928'559,
            std::get<BoundLiteralExpression>(ResultExpression(signed_minimums, 4).payload)
                .value.integer_value());

  ExpectBindError("SELECT \"missing\"", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: \"missing\"", BindEnvironment::Core(),
                  BindOptions{.enable_double_quoted_strings = false});
  ExpectBindError("SELECT 0x10000000000000000", catalog, BindErrorCode::InvalidLiteral,
                  "hex literal too big: 0x10000000000000000");
  const BoundSelect current_date =
      BindOrThrow("SELECT CURRENT_DATE, CURRENT_TIME, CURRENT_TIMESTAMP, 1", catalog);
  ASSERT_EQ(4U, current_date.result_columns().size());
  for (std::size_t idx = 0U; idx < 3U; ++idx) {
    EXPECT_EQ(BoundExpressionKind::CurrentTime,
              BoundExpressionKindOf(ResultExpression(current_date, idx)));
    EXPECT_TRUE(ResultExpression(current_date, idx).properties.has_function_flag);
  }
  EXPECT_FALSE(ResultExpression(current_date, 3U).properties.has_function_flag);
}

TEST(Binder, ResolvesRowidBooleanAndAliasQualificationRules) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select =
      BindOrThrow("SELECT TRUE, rowid, _rowid_, oid, \"Name\" FROM Items", catalog);

  const auto& truth_column = std::get<BoundColumnExpression>(ResultExpression(select, 0).payload);
  EXPECT_EQ(BoundSourceColumnId{4}, truth_column.column);
  const auto& declared_rowid = std::get<BoundColumnExpression>(ResultExpression(select, 1).payload);
  EXPECT_EQ(BoundSourceColumnId{3}, declared_rowid.column);
  EXPECT_TRUE(std::holds_alternative<BoundRowIdExpression>(ResultExpression(select, 2).payload));
  EXPECT_TRUE(std::holds_alternative<BoundRowIdExpression>(ResultExpression(select, 3).payload));
  EXPECT_EQ("Name", select.result_columns()[4].name);

  const BoundSelect qualified = BindOrThrow("SELECT main.q.Name FROM Items AS q", catalog);
  EXPECT_EQ("Name", qualified.result_columns().front().name);
  ExpectBindError("SELECT Items.Name FROM Items AS q", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: Items.Name");
  ExpectBindError("SELECT rowid FROM wr", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: rowid");
  ExpectBindError("SELECT `TRUE`", catalog, BindErrorCode::NoSuchColumn, "no such column: `TRUE`");
  ExpectBindError("SELECT [FALSE]", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: [FALSE]");
}

TEST(Binder, BindsSupportedOperatorsAndComparisonAffinity) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT +Name, -Score, ~id, NOT id, "
      "id+1, id-1, id*2, id/2, id%2, id<<1, id>>1, id&1, id|1, "
      "Name||'x', id AND Score, id OR Score, id=Score, Name='x', 1=2 "
      "FROM Items",
      catalog);

  constexpr std::array<BoundUnaryOperation, 4> kUnaryOperations{
      BoundUnaryOperation::Positive,
      BoundUnaryOperation::Negative,
      BoundUnaryOperation::BitwiseNot,
      BoundUnaryOperation::LogicalNot,
  };
  for (std::size_t index = 0; index < kUnaryOperations.size(); ++index) {
    const auto& unary = std::get<BoundUnaryExpression>(ResultExpression(select, index).payload);
    EXPECT_EQ(kUnaryOperations[index], unary.operation);
  }
  EXPECT_EQ(TypeAffinity::None, ResultExpression(select, 0).properties.affinity);
  ASSERT_TRUE(ResultExpression(select, 0).properties.collation.has_value());
  EXPECT_EQ(
      "NOCASE",
      CollationName(select, RequiredOptional(ResultExpression(select, 0).properties.collation)));

  constexpr std::array<BoundBinaryOperation, 12> kBinaryOperations{
      BoundBinaryOperation::Add,        BoundBinaryOperation::Subtract,
      BoundBinaryOperation::Multiply,   BoundBinaryOperation::Divide,
      BoundBinaryOperation::Remainder,  BoundBinaryOperation::ShiftLeft,
      BoundBinaryOperation::ShiftRight, BoundBinaryOperation::BitwiseAnd,
      BoundBinaryOperation::BitwiseOr,  BoundBinaryOperation::Concatenate,
      BoundBinaryOperation::LogicalAnd, BoundBinaryOperation::LogicalOr,
  };
  for (std::size_t index = 0; index < kBinaryOperations.size(); ++index) {
    const auto& binary =
        std::get<BoundBinaryExpression>(ResultExpression(select, index + 4U).payload);
    EXPECT_EQ(kBinaryOperations[index], binary.operation);
  }

  const auto& numeric = std::get<BoundComparisonExpression>(ResultExpression(select, 16).payload);
  const auto& text = std::get<BoundComparisonExpression>(ResultExpression(select, 17).payload);
  const auto& none = std::get<BoundComparisonExpression>(ResultExpression(select, 18).payload);
  EXPECT_EQ(TypeAffinity::Numeric, numeric.affinity);
  EXPECT_EQ(TypeAffinity::Text, text.affinity);
  EXPECT_EQ(TypeAffinity::None, none.affinity);
  EXPECT_EQ(TypeAffinity::None, ResultExpression(select, 16).properties.affinity);
}

TEST(Binder, RetainsNativeOnRetirementReachabilityInTheExistingByte) {
  EXPECT_EQ(1U, sizeof(BoundOnOrigin));
  EXPECT_EQ(2U, sizeof(std::optional<BoundOnOrigin>));
  EXPECT_EQ(16U, sizeof(BoundExpressionProperties));
  for (std::uint8_t ordinal = 0; ordinal < 64U; ++ordinal) {
    const BoundOnOrigin origin{ordinal};
    const auto retained = origin.WithRetirementBlocked();
    EXPECT_EQ(ordinal, retained.source_ordinal());
    EXPECT_TRUE(origin.retirement_reachable());
    EXPECT_FALSE(retained.retirement_reachable());
    EXPECT_FALSE(origin.IsOuter(true, false));
    EXPECT_TRUE(retained.IsOuter(true, false));
    EXPECT_FALSE(retained.IsOuter(false, false));
  }
  const auto catalog = TestCatalog();
  for (const std::size_t count : {2U, 64U}) {
    std::string sql = "SELECT 1 FROM Items t0";
    for (std::size_t source = 1; source < count; ++source) {
      sql += " LEFT JOIN Items t" + std::to_string(source) + " ON ";
      sql += source + 1U == count ? "1 IN (abs(-9223372036854775808) OR 1,2)" : "1";
    }
    const BoundSelect bound = BindOrThrow(sql, catalog);
    const auto sources = bound.table_sources();
    ASSERT_EQ(count, sources.size());
    ASSERT_TRUE(sources.back().on.has_value());
    const auto expect_origin = [&](BoundExpressionId id, bool reachable) {
      const auto& origin = bound.expression(id).properties.on_origin;
      ASSERT_TRUE(origin.has_value());
      EXPECT_EQ(static_cast<std::uint8_t>(count - 1U), origin->source_ordinal());
      EXPECT_EQ(reachable, origin->retirement_reachable());
      EXPECT_EQ(!reachable, origin->IsOuter(true, false));
      EXPECT_FALSE(origin->IsOuter(false, false));
    };
    const auto condition = *sources.back().on;
    expect_origin(condition, true);
    const auto& membership = std::get<BoundInExpression>(bound.expression(condition).payload);
    expect_origin(membership.operand, true);
    ASSERT_EQ(2U, membership.values.size());
    expect_origin(membership.values[0], false);
    expect_origin(membership.values[1], false);
    const auto& logical =
        std::get<BoundBinaryExpression>(bound.expression(membership.values[0]).payload);
    expect_origin(logical.left, false);
    expect_origin(logical.right, false);
    const auto& function =
        std::get<BoundScalarCallExpression>(bound.expression(logical.left).payload);
    ASSERT_EQ(1U, function.arguments.size());
    expect_origin(function.arguments[0], false);
  }
  const BoundSelect aliased = BindOrThrow(
      "SELECT 1 AS yes FROM Items a LEFT JOIN Items b ON 1 IN (abs(a.id) OR yes,2)", catalog);
  const auto& alias_in =
      std::get<BoundInExpression>(aliased.expression(*aliased.table_sources()[1].on).payload);
  const auto& alias_or =
      std::get<BoundBinaryExpression>(aliased.expression(alias_in.values[0]).payload);
  EXPECT_FALSE(aliased.expression(alias_or.right).properties.on_origin.has_value());
  const BoundSelect scoped = BindOrThrow(
      "SELECT 1 FROM Items a LEFT JOIN Items b "
      "ON 1 IN ((SELECT abs(0) OR 1),2) AND a.id>0",
      catalog);
  const auto& conjunction =
      std::get<BoundBinaryExpression>(scoped.expression(*scoped.table_sources()[1].on).payload);
  ASSERT_TRUE(scoped.expression(conjunction.right).properties.on_origin.has_value());
  EXPECT_TRUE(scoped.expression(conjunction.right).properties.on_origin->retirement_reachable());
  const auto& scoped_in = std::get<BoundInExpression>(scoped.expression(conjunction.left).payload);
  const BoundExpression& query_expression = scoped.expression(scoped_in.values[0]);
  ASSERT_TRUE(query_expression.properties.on_origin.has_value());
  EXPECT_FALSE(query_expression.properties.on_origin->retirement_reachable());
  const auto& query = std::get<BoundSubqueryExpression>(query_expression.payload);
  const auto& child =
      std::get<BoundSelectCore>(scoped.query_cores()[scoped.query(query.query).core_begin]);
  EXPECT_FALSE(
      scoped.expression(child.result_columns[0].expression).properties.on_origin.has_value());
}

TEST(Binder, PublishesNativeOnSourceOrdinalsInTheExistingProperties) {
  static_assert(sizeof(BoundExpressionProperties) == 16);
  static_assert(sizeof(BoundExpression) <= 112);
  const BoundSelect bound =
      BindOrThrow("SELECT a.id FROM Items a LEFT JOIN Items b ON a.id=b.id", TestCatalog());
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[0]);
  ASSERT_EQ(2U, core.table_sources.size());
  ASSERT_TRUE(core.table_sources[1].on.has_value());
  const BoundExpression& condition = bound.expression(*core.table_sources[1].on);
  const auto& comparison = std::get<BoundComparisonExpression>(condition.payload);
  const std::optional<BoundOnOrigin> owner{BoundOnOrigin{1}};
  EXPECT_EQ(owner, condition.properties.on_origin);
  EXPECT_EQ(owner, bound.expression(comparison.left).properties.on_origin);
  EXPECT_EQ(owner, bound.expression(comparison.right).properties.on_origin);
  EXPECT_FALSE(
      bound.expression(core.result_columns[0].expression).properties.on_origin.has_value());
}

TEST(Binder, KeepsNativeOnOriginsAcrossAliasReplacementAndSyntheticConstructors) {
  const auto catalog = TestCatalog();
  const std::optional<BoundOnOrigin> owner{BoundOnOrigin{1}};
  const BoundSelect aliased = BindOrThrow(
      "SELECT 1 AS yes FROM Items a LEFT JOIN Items b ON abs(a.id) OR (0 OR yes)", catalog);
  const auto& core = std::get<BoundSelectCore>(aliased.query_cores()[0]);
  const auto& outer =
      std::get<BoundBinaryExpression>(aliased.expression(*core.table_sources[1].on).payload);
  const auto& inner = std::get<BoundBinaryExpression>(aliased.expression(outer.right).payload);
  EXPECT_EQ(owner, aliased.expression(outer.left).properties.on_origin);
  EXPECT_EQ(owner, aliased.expression(outer.right).properties.on_origin);
  EXPECT_EQ(owner, aliased.expression(inner.left).properties.on_origin);
  EXPECT_FALSE(aliased.expression(inner.right).properties.on_origin.has_value());
  EXPECT_EQ(BoundTruthHint::AlwaysTrue, aliased.expression(inner.right).properties.truth_hint);
  for (const std::string_view predicate : {"yes", "+yes", "likely(yes)"}) {
    const BoundSelect bound = BindOrThrow(
        "SELECT 1 AS yes FROM Items a LEFT JOIN Items b ON " + std::string{predicate}, catalog);
    const auto& select = std::get<BoundSelectCore>(bound.query_cores()[0]);
    EXPECT_EQ(predicate == "yes" ? std::nullopt : owner,
              bound.expression(*select.table_sources[1].on).properties.on_origin);
  }
  for (const std::string_view predicate :
       {"0 AND missing_name", "FALSE", "a.id IN (1)", "abs(a.id) IN ()", "1 IS NULL"}) {
    SCOPED_TRACE(predicate);
    const BoundSelect bound = BindOrThrow(
        "SELECT a.id FROM Items a LEFT JOIN Items b ON " + std::string{predicate}, catalog);
    const auto& select = std::get<BoundSelectCore>(bound.query_cores()[0]);
    EXPECT_EQ(owner, bound.expression(*select.table_sources[1].on).properties.on_origin);
  }
}

TEST(Binder, SeparatesGeneratedUsingOriginsFromChildQueryAndOutputValues) {
  const auto catalog = TestCatalog();
  const BoundSelect using_columns =
      BindOrThrow("SELECT * FROM Items a FULL JOIN Items b USING(id,Name)", catalog);
  const auto& core = std::get<BoundSelectCore>(using_columns.query_cores()[0]);
  const BoundExpression& root = using_columns.expression(*core.table_sources[1].on);
  EXPECT_FALSE(root.properties.on_origin.has_value());
  const auto& conjunction = std::get<BoundBinaryExpression>(root.payload);
  for (const auto id : {conjunction.left, conjunction.right}) {
    const BoundExpression& equality = using_columns.expression(id);
    EXPECT_EQ(std::optional{BoundOnOrigin{1}}, equality.properties.on_origin);
    const auto& comparison = std::get<BoundComparisonExpression>(equality.payload);
    EXPECT_FALSE(using_columns.expression(comparison.left).properties.on_origin.has_value());
    EXPECT_FALSE(using_columns.expression(comparison.right).properties.on_origin.has_value());
  }
  const BoundSelect nested = BindOrThrow(
      "SELECT 1 FROM Items a JOIN Items b ON a.id=b.id LEFT JOIN Items c "
      "ON (SELECT x.id FROM Items x FULL JOIN Items y USING(id) LIMIT 1)",
      catalog);
  const auto& parent = std::get<BoundSelectCore>(nested.query_cores()[0]);
  const BoundExpression& query = nested.expression(*parent.table_sources[2].on);
  EXPECT_EQ(std::optional{BoundOnOrigin{2}}, query.properties.on_origin);
  const auto& subquery = std::get<BoundSubqueryExpression>(query.payload);
  const auto& child =
      std::get<BoundSelectCore>(nested.query_cores()[nested.query(subquery.query).core_begin]);
  EXPECT_EQ(std::optional{BoundOnOrigin{1}},
            nested.expression(*child.table_sources[1].on).properties.on_origin);
  EXPECT_FALSE(
      nested.expression(child.result_columns[0].expression).properties.on_origin.has_value());
}

TEST(Binder, RestoresNativeOnOriginsForJoinKindsAndFreshQueryInstances) {
  const auto catalog = TestCatalog();
  for (const std::string_view join :
       {"JOIN", "INNER JOIN", "CROSS JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    SCOPED_TRACE(join);
    const BoundSelect bound =
        BindOrThrow("SELECT a.id FROM Items a " + std::string{join} + " Items b ON ?1", catalog);
    const auto& core = std::get<BoundSelectCore>(bound.query_cores()[0]);
    ASSERT_TRUE(core.table_sources[1].on.has_value());
    EXPECT_EQ(std::optional{BoundOnOrigin{1}},
              bound.expression(*core.table_sources[1].on).properties.on_origin);
  }
  const BoundSelect copied =
      BindOrThrow("SELECT (SELECT 1) AS yes FROM Items a LEFT JOIN Items b ON yes", catalog);
  EXPECT_EQ(3U, copied.query_count());
  EXPECT_TRUE(std::ranges::all_of(copied.expressions(), [](const BoundExpression& expression) {
    return !expression.properties.on_origin.has_value();
  }));
}

TEST(Binder, ClearsParentOnOriginBeforeExpandingChildQueryWildcards) {
  const auto catalog = TestCatalog();
  for (const std::string_view projection : {"*", "x.*"}) {
    SCOPED_TRACE(projection);
    const BoundSelect bound =
        BindOrThrow("SELECT 1 FROM Items a LEFT JOIN Items b ON EXISTS(SELECT " +
                        std::string{projection} + " FROM Items x)",
                    catalog);
    const auto& parent = std::get<BoundSelectCore>(bound.query_cores()[0]);
    const BoundExpression& expression = bound.expression(*parent.table_sources[1].on);
    EXPECT_EQ(std::optional{BoundOnOrigin{1}}, expression.properties.on_origin);
    const auto& query = std::get<BoundSubqueryExpression>(expression.payload);
    const auto& child =
        std::get<BoundSelectCore>(bound.query_cores()[bound.query(query.query).core_begin]);
    ASSERT_EQ(1U, child.table_sources.size());
    ASSERT_FALSE(child.result_columns.empty());
    for (const BoundResultColumn& column : child.result_columns) {
      EXPECT_FALSE(bound.expression(column.expression).properties.on_origin.has_value());
    }
  }
}

TEST(Binder, BoundsNativeOnOrdinalsByDeclaredCorePosition) {
  std::string sql = "SELECT s0.id FROM Items s0";
  for (std::size_t index = 1; index < 64U; ++index) {
    sql += " LEFT JOIN Items s" + std::to_string(index) + " ON 1";
  }
  const BoundSelect bound = BindOrThrow(sql, TestCatalog());
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[0]);
  ASSERT_EQ(64U, core.table_sources.size());
  for (std::size_t index = 1; index < core.table_sources.size(); ++index) {
    const auto id = *core.table_sources[index].on;
    EXPECT_EQ(std::optional{BoundOnOrigin{static_cast<std::uint8_t>(index)}},
              bound.expression(id).properties.on_origin);
  }
}

TEST(Binder, RetainsTheWhereIdentityBeforeHavingTransfer) {
  const auto catalog = TestCatalog();
  const BoundSelect transferred = BindOrThrow(
      "SELECT a.id,count(*) FROM Items a LEFT JOIN Items b ON a.id=b.id "
      "WHERE a.id>0 GROUP BY a.id HAVING a.id<5",
      catalog);
  const auto& core = std::get<BoundSelectCore>(transferred.query_cores()[0]);
  ASSERT_TRUE(core.pre_having_where.has_value());
  ASSERT_TRUE(core.where.has_value());
  EXPECT_NE(core.pre_having_where, core.where);
  const auto& appended =
      std::get<BoundBinaryExpression>(transferred.expression(*core.where).payload);
  EXPECT_EQ(*core.pre_having_where, appended.left);
  const BoundSelect only_having = BindOrThrow(
      "SELECT a.id,count(*) FROM Items a LEFT JOIN Items b ON a.id=b.id "
      "GROUP BY a.id HAVING a.id IS NOT NULL",
      catalog);
  const auto& having_core = std::get<BoundSelectCore>(only_having.query_cores()[0]);
  EXPECT_FALSE(having_core.pre_having_where.has_value());
  EXPECT_TRUE(having_core.where.has_value());
  const BoundSelect ordinary = BindOrThrow("SELECT id FROM Items WHERE id>0", catalog);
  const auto& ordinary_core = std::get<BoundSelectCore>(ordinary.query_cores()[0]);
  EXPECT_EQ(ordinary_core.where, ordinary_core.pre_having_where);
}

TEST(Binder, KeepsPreHavingWhereIdentitiesInMovedCompoundQueryOwners) {
  BoundSelect original = BindOrThrow(
      "SELECT id,count(*) FROM Items WHERE id>0 GROUP BY id HAVING id<5 "
      "UNION ALL SELECT id,count(*) FROM Items WHERE id>1 GROUP BY id",
      TestCatalog());
  BoundSelect moved = std::move(original);
  ASSERT_EQ(2U, moved.query_cores().size());
  const auto& left = std::get<BoundSelectCore>(moved.query_cores()[0]);
  const auto& right = std::get<BoundSelectCore>(moved.query_cores()[1]);
  ASSERT_TRUE(left.pre_having_where.has_value());
  ASSERT_TRUE(right.pre_having_where.has_value());
  EXPECT_NE(left.where, left.pre_having_where);
  EXPECT_EQ(right.where, right.pre_having_where);
  EXPECT_NE(left.pre_having_where, right.pre_having_where);
  EXPECT_TRUE(std::holds_alternative<BoundComparisonExpression>(
      moved.expression(*left.pre_having_where).payload));
  EXPECT_TRUE(std::holds_alternative<BoundComparisonExpression>(
      moved.expression(*right.pre_having_where).payload));
}

TEST(Binder, PublishesNativeFunctionConstructionFlags) {
  const auto catalog = TestCatalog();
  BoundSelect select = BindOrThrow(
      "SELECT abs(1),+abs(1),abs(1)+2,abs(1) COLLATE BINARY,"
      "(abs(1) COLLATE BINARY)+2,coalesce(1,2),iif(1,2,3),likely(1)",
      catalog);
  const std::array expected{true, true, true, false, false, true, true, true};
  const BoundSelect moved = std::move(select);
  ASSERT_EQ(expected.size(), moved.result_columns().size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(expected[index], ResultExpression(moved, index).properties.has_function_flag);
  }
}

TEST(Binder, RetainsFunctionConstructionFlagsAcrossAliasParents) {
  struct Case {
    std::string_view predicate;
    bool has_function;
  };
  const std::array cases{
      Case{.predicate = "f", .has_function = true},
      Case{.predicate = "(f)", .has_function = true},
      Case{.predicate = "+f", .has_function = false},
      Case{.predicate = "f+0", .has_function = false},
      Case{.predicate = "f COLLATE BINARY", .has_function = false},
      Case{.predicate = "likely(f)", .has_function = true},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.predicate);
    const BoundSelect bound =
        BindOrThrow("SELECT abs(1) AS f FROM Items WHERE " + std::string{test.predicate}, catalog);
    EXPECT_TRUE(ResultExpression(bound, 0).properties.has_function_flag);
    const auto predicate = RequiredOptional(bound.where_expression());
    EXPECT_EQ(test.has_function, bound.expression(predicate).properties.has_function_flag);
    EXPECT_TRUE(std::ranges::any_of(bound.expressions(), [](const BoundExpression& expression) {
      return std::holds_alternative<BoundAliasReferenceExpression>(expression.payload) &&
             expression.properties.has_function_flag;
    }));
  }
}

TEST(Binder, PreservesFunctionFlagsAcrossQueriesAndNormalizedExpressions) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT abs(1)),abs((SELECT 1)),0 AND abs(1),"
      "(abs(1) COLLATE BINARY) IN (),abs(1) IN (),"
      "abs(1) IN (1),1 IN (1,abs(1),2),(SELECT 1 LIMIT abs(1))",
      TestCatalog());
  const std::array expected{false, true, true, false, true, true, true, false};
  ASSERT_EQ(expected.size(), bound.result_columns().size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(expected[index], ResultExpression(bound, index).properties.has_function_flag);
  }
  const auto& empty = std::get<BoundBinaryExpression>(ResultExpression(bound, 4).payload);
  EXPECT_FALSE(bound.expression(empty.left).properties.has_function_flag);
  EXPECT_TRUE(bound.expression(empty.right).properties.has_function_flag);
  const auto& equality = std::get<BoundComparisonExpression>(ResultExpression(bound, 5).payload);
  EXPECT_TRUE(bound.expression(equality.left).properties.has_function_flag);
  EXPECT_FALSE(bound.expression(equality.right).properties.has_function_flag);
  const auto& query = std::get<BoundSubqueryExpression>(ResultExpression(bound, 7).payload);
  const auto& limit = RequiredOptional(bound.query(query.query).limit);
  EXPECT_TRUE(bound.expression(limit.limit).properties.has_function_flag);
}

TEST(Binder, DistinguishesConstructedAndNameReplacementCoalesceFlags) {
  const auto catalog = TestCatalog();
  const BoundSelect named =
      BindOrThrow("SELECT id,* FROM Items a FULL JOIN Items b USING(id)", catalog);
  bool found_name_replacement = false;
  for (const auto& expression : named.expressions()) {
    if (std::holds_alternative<BoundCoalesceExpression>(expression.payload)) {
      found_name_replacement = true;
      EXPECT_FALSE(expression.properties.has_function_flag);
    }
  }
  EXPECT_TRUE(found_name_replacement);
  for (const auto& column : named.result_columns()) {
    EXPECT_FALSE(named.expression(column.expression).properties.has_function_flag);
  }

  const BoundSelect constructed = BindOrThrow(
      "SELECT id FROM Items a FULL JOIN Items b USING(id) RIGHT JOIN Items c USING(id)", catalog);
  EXPECT_TRUE(std::ranges::any_of(constructed.expressions(), [](const BoundExpression& expression) {
    return std::holds_alternative<BoundCoalesceExpression>(expression.payload) &&
           expression.properties.has_function_flag;
  }));
  const auto& core = std::get<BoundSelectCore>(constructed.query_cores()[0]);
  ASSERT_EQ(3U, core.table_sources.size());
  const auto condition = RequiredOptional(core.table_sources[2].on);
  EXPECT_TRUE(constructed.expression(condition).properties.has_function_flag);
  EXPECT_FALSE(ResultExpression(constructed, 0).properties.has_function_flag);
}

TEST(Binder, PublishesNativeQueryFlagsWithoutReplacingSemanticContainment) {
  const auto catalog = TestCatalog();
  BoundSelect select = BindOrThrow(
      "SELECT (SELECT 1),+(SELECT 1),((SELECT 1) COLLATE BINARY),"
      "abs((SELECT 1)),coalesce((SELECT 1),2),iif(1,(SELECT 1),2),"
      "EXISTS(SELECT 1),0 AND (SELECT 1),(SELECT 1) IN (),"
      "(SELECT 1) IN (1)",
      catalog);
  const std::array flags{true, true, false, true, true, true, true, false, false, true};
  const std::array semantic{true, true, true, true, true, true, true, false, false, true};
  BoundSelect moved = std::move(select);
  ASSERT_EQ(flags.size(), moved.result_columns().size());
  for (std::size_t index = 0; index < flags.size(); ++index) {
    SCOPED_TRACE(index);
    const auto id = moved.result_columns()[index].expression;
    EXPECT_EQ(flags[index], moved.expression(id).properties.has_subquery_flag);
    EXPECT_EQ(semantic[index],
              BoundExpressionContainsQuery(moved.expressions(), id, moved.aggregate_invocations()));
  }
}

TEST(Binder, InspectsDeepMutationGuardQueriesOnTheDefaultStack) {
  const auto catalog = TestCatalog();
  for (const bool query : {false, true}) {
    SCOPED_TRACE(query);
    const std::string predicate =
        DeepInspectionExpression(query ? "Id+((SELECT ?1) COLLATE BINARY)" : "Id");
    const BoundStatement statement =
        BindStatementOrThrow("DELETE FROM Items WHERE " + predicate, catalog);
    const auto& deletion = std::get<BoundDelete>(statement);
    ASSERT_TRUE(deletion.where_expression().has_value());
    ASSERT_TRUE(deletion.target().indexes.empty());
    EXPECT_FALSE(
        deletion.expressions()[deletion.where_expression()->value()].properties.has_subquery_flag);
    EXPECT_EQ(query,
              BoundExpressionContainsQuery(deletion.expressions(), *deletion.where_expression()));
  }
}

TEST(Binder, InspectsAggregateQueryArgumentsBeforeFilterAndOrdering) {
  const BoundSelect bound = BindOrThrow(
      "SELECT group_concat(id ORDER BY (SELECT 2)) FILTER (WHERE (SELECT 1)) FROM Items",
      TestCatalog());
  ASSERT_EQ(1U, bound.aggregate_invocations().size());
  const auto root = bound.result_columns().front().expression;
  const auto& original = bound.aggregate_invocations().front();
  ASSERT_TRUE(original.filter.has_value());
  ASSERT_EQ(1U, original.order_by.size());
  const auto ordinary = original.arguments.front();
  const auto query = *original.filter;
  const BoundExpressionId unreachable{std::numeric_limits<std::uint32_t>::max()};
  std::array invocations{original};
  invocations[0].arguments = {query};
  invocations[0].filter = unreachable;
  invocations[0].order_by[0].expression = unreachable;
  EXPECT_TRUE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
  invocations[0].arguments = {ordinary};
  invocations[0].filter = query;
  EXPECT_TRUE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
  invocations[0].filter = ordinary;
  invocations[0].order_by[0].expression = query;
  EXPECT_TRUE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
  invocations[0].order_by[0].expression = ordinary;
  EXPECT_FALSE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
}

TEST(Binder, PreservesConstructionQueryFlagsAcrossAliasCopiesAndLateFunctionModifiers) {
  const auto catalog = TestCatalog();
  for (const std::string_view predicate : {"q OR id", "+q OR id", "likely(q) OR id", "(q+0) OR id",
                                           "(q COLLATE BINARY) OR id", "q=NULL", "NULL=q"}) {
    SCOPED_TRACE(predicate);
    const BoundSelect select =
        BindOrThrow("SELECT (SELECT 1) AS q FROM Items WHERE " + std::string{predicate}, catalog);
    const auto id = RequiredOptional(select.where_expression());
    EXPECT_FALSE(select.expression(id).properties.has_subquery_flag);
    EXPECT_TRUE(
        BoundExpressionContainsQuery(select.expressions(), id, select.aggregate_invocations()));
    ASSERT_EQ(3U, select.query_count());
    EXPECT_TRUE(std::ranges::any_of(select.expressions(), [](const BoundExpression& expression) {
      return std::holds_alternative<BoundAliasReferenceExpression>(expression.payload) &&
             expression.properties.has_subquery_flag;
    }));
  }
  for (const std::string_view sql : {
           "SELECT sum(id ORDER BY (SELECT 1)) FROM Items",
           "SELECT sum(id) FILTER (WHERE (SELECT 1)) FROM Items",
           "SELECT sum(id ORDER BY (SELECT 1)) FILTER (WHERE (SELECT 1)) FROM Items",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect select = BindOrThrow(sql, catalog);
    const auto id = select.result_columns()[0].expression;
    EXPECT_FALSE(select.expression(id).properties.has_subquery_flag);
    EXPECT_TRUE(
        BoundExpressionContainsQuery(select.expressions(), id, select.aggregate_invocations()));
  }
  const BoundSelect arguments =
      BindOrThrow("SELECT sum((SELECT 1) ORDER BY id) FROM Items", catalog);
  EXPECT_TRUE(ResultExpression(arguments, 0).properties.has_subquery_flag);
  const BoundSelect ordered =
      BindOrThrow("SELECT (SELECT 1) AS q ORDER BY q COLLATE BINARY", catalog);
  ASSERT_EQ(1U, ordered.order_by().size());
  EXPECT_FALSE(ordered.expression(ordered.order_by()[0].expression).properties.has_subquery_flag);
}

TEST(Binder, RestoresConstructionQueryFlagsForGeneratedJoinsAndEarlyValues) {
  const auto catalog = TestCatalog();
  const BoundSelect joined =
      BindOrThrow("SELECT (SELECT id FROM Items a FULL JOIN Items b USING(id) LIMIT 1)", catalog);
  EXPECT_TRUE(ResultExpression(joined, 0).properties.has_subquery_flag);
  for (const BoundExpression& expression : joined.expressions()) {
    if (!std::holds_alternative<BoundSubqueryExpression>(expression.payload)) {
      EXPECT_FALSE(expression.properties.has_subquery_flag);
    }
  }
  const BoundSelect values = BindOrThrow("VALUES((SELECT 1)),(2)", catalog);
  const auto& rows = std::get<BoundValuesCore>(values.query_cores()[0]).rows;
  ASSERT_EQ(2U, rows.size());
  EXPECT_TRUE(values.expression(rows[0][0]).properties.has_subquery_flag);
  EXPECT_FALSE(values.expression(rows[1][0]).properties.has_subquery_flag);
}

TEST(Binder, DerivesSyntheticConstructionQueryFlagsFromTheirOwnInputs) {
  const BoundSelect select = BindOrThrow(
      "SELECT (SELECT 1) IN (NULL),abs((SELECT 1)) IN (),"
      "(SELECT 1 LIMIT (SELECT 2))",
      TestCatalog());
  const auto& comparison = std::get<BoundComparisonExpression>(ResultExpression(select, 0).payload);
  EXPECT_TRUE(ResultExpression(select, 0).properties.has_subquery_flag);
  EXPECT_TRUE(select.expression(comparison.left).properties.has_subquery_flag);
  EXPECT_FALSE(select.expression(comparison.right).properties.has_subquery_flag);
  const auto& empty = std::get<BoundBinaryExpression>(ResultExpression(select, 1).payload);
  EXPECT_TRUE(ResultExpression(select, 1).properties.has_subquery_flag);
  EXPECT_FALSE(select.expression(empty.left).properties.has_subquery_flag);
  EXPECT_TRUE(select.expression(empty.right).properties.has_subquery_flag);
  const auto& scalar = std::get<BoundSubqueryExpression>(ResultExpression(select, 2).payload);
  const auto& limit = RequiredOptional(select.query(scalar.query).limit);
  EXPECT_TRUE(select.expression(limit.limit).properties.has_subquery_flag);
}

TEST(Binder, PreservesHavingShapeAndOriginalFlagsAcrossAliasResolution) {
  const auto catalog = TestCatalog();
  for (const bool alias : {false, true}) {
    const std::string projection = alias ? "id,(SELECT 1) AS q" : "id";
    const std::string operand = alias ? "q" : "(SELECT 1)";
    const BoundSelect select =
        BindOrThrow("SELECT " + projection + " FROM Items GROUP BY id HAVING " + operand +
                        " AND count() AND count()=0",
                    catalog);
    const auto& core = std::get<BoundSelectCore>(select.query_cores()[0]);
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_TRUE(core.aggregate->having.has_value());
    const auto id = *core.aggregate->having;
    EXPECT_EQ(!alias, select.expression(id).properties.has_subquery_flag);
    const auto& binary = std::get<BoundBinaryExpression>(select.expression(id).payload);
    EXPECT_EQ(!alias, select.expression(binary.left).properties.has_subquery_flag);
    EXPECT_TRUE(
        BoundExpressionContainsQuery(select.expressions(), id, select.aggregate_invocations()));
  }
  const BoundSelect right = BindOrThrow(
      "SELECT id FROM Items GROUP BY id HAVING (SELECT 1) AND (count() AND count()=0)", catalog);
  const auto& right_core = std::get<BoundSelectCore>(right.query_cores()[0]);
  const auto& right_root =
      std::get<BoundBinaryExpression>(right.expression(*right_core.aggregate->having).payload);
  EXPECT_TRUE(
      std::holds_alternative<BoundBinaryExpression>(right.expression(right_root.right).payload));
  const BoundSelect moved = BindOrThrow(
      "SELECT id FROM Items GROUP BY id HAVING id>0 AND (SELECT 1) AND count() AND count()=0",
      catalog);
  const auto& moved_core = std::get<BoundSelectCore>(moved.query_cores()[0]);
  ASSERT_TRUE(moved_core.where.has_value());
  ASSERT_TRUE(moved_core.aggregate->having.has_value());
  EXPECT_TRUE(moved.expression(*moved_core.aggregate->having).properties.has_subquery_flag);
}

TEST(Binder, PublishesExpressionMetadataAndTruthTestTransparency) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect metadata =
      BindOrThrow("SELECT Name, (Name), Name COLLATE BINARY, +Name, Name||'' FROM Items", catalog);

  EXPECT_EQ(std::optional<std::string>{"TEXT"}, metadata.result_columns()[0].declared_type);
  EXPECT_EQ(std::optional<std::string>{"TEXT"}, metadata.result_columns()[1].declared_type);
  EXPECT_FALSE(metadata.result_columns()[2].declared_type.has_value());
  EXPECT_FALSE(metadata.result_columns()[3].declared_type.has_value());
  EXPECT_FALSE(metadata.result_columns()[4].declared_type.has_value());
  EXPECT_EQ("Name COLLATE BINARY", metadata.result_columns()[2].name);
  EXPECT_EQ("+Name", metadata.result_columns()[3].name);
  EXPECT_EQ("Name||''", metadata.result_columns()[4].name);
  EXPECT_EQ(TypeAffinity::Text, metadata.result_columns()[2].affinity);
  EXPECT_EQ(TypeAffinity::None, metadata.result_columns()[3].affinity);

  const BoundSelect truth = BindOrThrow(
      "SELECT 0.5 IS TRUE, 0.5 IS (FALSE), "
      "0.5 IS TRUE COLLATE missing, 0.5 IS likely(TRUE), "
      "0.5 IS likelihood(TRUE,0.5), 0.5 IS NOT FALSE",
      catalog);
  EXPECT_TRUE(std::holds_alternative<BoundTruthTestExpression>(ResultExpression(truth, 0).payload));
  EXPECT_TRUE(std::holds_alternative<BoundTruthTestExpression>(ResultExpression(truth, 1).payload));
  EXPECT_TRUE(std::holds_alternative<BoundTruthTestExpression>(ResultExpression(truth, 2).payload));
  EXPECT_TRUE(
      std::holds_alternative<BoundComparisonExpression>(ResultExpression(truth, 3).payload));
  EXPECT_TRUE(
      std::holds_alternative<BoundComparisonExpression>(ResultExpression(truth, 4).payload));
  const auto& negated = std::get<BoundTruthTestExpression>(ResultExpression(truth, 5).payload);
  EXPECT_EQ(BoundTruthValue::False, negated.expected);
  EXPECT_TRUE(negated.negated);
  ASSERT_TRUE(ResultExpression(truth, 2).properties.collation.has_value());
  EXPECT_EQ(
      "missing",
      CollationName(truth, RequiredOptional(ResultExpression(truth, 2).properties.collation)));
}

TEST(Binder, PublishesOnlyPinnedSqliteScalarTruthHints) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT TRUE, FALSE, 0, 1, (0), 0x10, 0x7fffffff, "
      "0x80000000, 0x8000000000000000, 0xffffffffffffffff, "
      "-1, +1, 2147483648, 1_0, 0.0, NULL, "
      "1 IS NULL, 1 IS NOT NULL, +1 IS NULL, "
      "1 COLLATE BINARY",
      catalog);

  const std::array<BoundTruthHint, 20> expected{
      BoundTruthHint::AlwaysTrue,  BoundTruthHint::AlwaysFalse, BoundTruthHint::AlwaysFalse,
      BoundTruthHint::AlwaysTrue,  BoundTruthHint::AlwaysFalse, BoundTruthHint::AlwaysTrue,
      BoundTruthHint::AlwaysTrue,  BoundTruthHint::None,        BoundTruthHint::None,
      BoundTruthHint::None,        BoundTruthHint::None,        BoundTruthHint::None,
      BoundTruthHint::None,        BoundTruthHint::None,        BoundTruthHint::None,
      BoundTruthHint::None,        BoundTruthHint::AlwaysFalse, BoundTruthHint::AlwaysTrue,
      BoundTruthHint::AlwaysFalse, BoundTruthHint::None,
  };
  ASSERT_EQ(expected.size(), select.result_columns().size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(expected[index], ResultExpression(select, index).properties.truth_hint) << index;
  }

  const BoundSelect alias = BindOrThrow("SELECT 0 AS never WHERE never", catalog);
  ASSERT_TRUE(alias.where_expression().has_value());
  EXPECT_EQ(BoundTruthHint::AlwaysFalse,
            alias.expression(RequiredOptional(alias.where_expression())).properties.truth_hint);
}

TEST(Binder, ResolvesNormalizedIntegerClauseOrdinals) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view expression : {
           "1 IS NOT NULL",
           "1.5 IS NOT NULL",
           "'x' IS NOT NULL",
           "x'CAFE' IS NOT NULL",
           "(+1) IS NOT NULL",
           "+(1 IS NOT NULL)",
           "- - (1 IS NOT NULL)",
           "(1 IS NOT NULL) COLLATE BINARY",
       }) {
    SCOPED_TRACE(expression);
    for (const std::string_view prefix : {
             "SELECT Name FROM Items ORDER BY ",
             "SELECT 3 UNION ALL SELECT 2 ORDER BY ",
             "VALUES(3),(1) UNION ALL SELECT 2 ORDER BY ",
         }) {
      SCOPED_TRACE(prefix);
      const BoundSelect select =
          BindOrThrow(std::string{prefix} + std::string{expression}, catalog);
      ASSERT_EQ(1U, select.order_by().size());
      EXPECT_EQ(std::optional<std::size_t>{0}, select.order_by().front().result_column);
    }
    const BoundSelect grouped =
        BindOrThrow("SELECT Name,count(*) FROM Items GROUP BY " + std::string{expression}, catalog);
    const auto& core = std::get<BoundSelectCore>(grouped.query_cores().front());
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_EQ(1U, core.aggregate->group_by.size());
    EXPECT_EQ(std::optional<std::size_t>{0}, core.aggregate->group_by.front().result_column);
    EXPECT_TRUE(core.aggregate->group_by.front().ordinal_reference);
  }

  const BoundSelect copied = BindOrThrow(
      "SELECT (SELECT o.Name) AS x FROM Items o ORDER BY (1 IS NOT NULL) COLLATE BINARY", catalog);
  ASSERT_EQ(1U, copied.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{0}, copied.order_by().front().result_column);
  EXPECT_EQ("BINARY", CollationName(copied, copied.order_by().front().collation));
  EXPECT_TRUE(
      copied.expression(copied.order_by().front().expression).properties.has_explicit_collation);
}

TEST(Binder, PreservesNormalizedOrdinalBoundariesAndRangePriority) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view expression : {
           "TRUE",
           "7 NOT IN ()",
           "1+0",
           "2147483648",
           "NULL IS NULL",
           "+((1 IS NOT NULL) COLLATE BINARY)",
       }) {
    SCOPED_TRACE(expression);
    const BoundSelect ordered =
        BindOrThrow("SELECT Name FROM Items ORDER BY " + std::string{expression}, catalog);
    ASSERT_EQ(1U, ordered.order_by().size());
    EXPECT_FALSE(ordered.order_by().front().result_column.has_value());
    const BoundSelect grouped =
        BindOrThrow("SELECT Name,count(*) FROM Items GROUP BY " + std::string{expression}, catalog);
    const auto& core = std::get<BoundSelectCore>(grouped.query_cores().front());
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_EQ(1U, core.aggregate->group_by.size());
    EXPECT_FALSE(core.aggregate->group_by.front().ordinal_reference);
  }
  for (const std::string_view expression : {
           "1 IS NULL",
           "'x' IS NULL",
           "-(1 IS NOT NULL)",
           "0 AND missing",
           "(7 IN ()) AND 999",
           "(0 AND missing) COLLATE missing_collation",
       }) {
    SCOPED_TRACE(expression);
    ExpectBindError("SELECT Name FROM Items ORDER BY " + std::string{expression}, catalog,
                    BindErrorCode::OrderByTermOutOfRange,
                    "1 ORDER BY term out of range - should be between 1 and 1");
    ExpectBindError("SELECT Name,count(*) FROM Items GROUP BY " + std::string{expression}, catalog,
                    BindErrorCode::GroupByTermOutOfRange,
                    "1 GROUP BY term out of range - should be between 1 and 2");
  }
  ExpectBindError("SELECT count(*) FROM Items GROUP BY 1 IS NOT NULL", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
  ExpectBindError("SELECT 3 UNION ALL SELECT 2 ORDER BY missing_first,0 AND missing", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "2 ORDER BY term out of range - should be between 1 and 1");
  ExpectBindError("SELECT 3 UNION ALL SELECT 2 ORDER BY 1 IS NOT NULL,missing_later", catalog,
                  BindErrorCode::CompoundOrderByTerm,
                  "2 ORDER BY term does not match any column in the result set");
}

TEST(Binder, ResolvesOrderByAliasesOrdinalsExpressionsAndMetadata) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT Name AS x,Score AS x,Name FROM Items "
      "ORDER BY x DESC NULLS FIRST,2 COLLATE nocase,Name,+1,2147483648",
      catalog);
  ASSERT_EQ(5U, select.order_by().size());

  const BoundOrderingTerm& alias = select.order_by()[0];
  EXPECT_EQ(0U, alias.result_column);
  EXPECT_EQ(SortOrder::Descending, alias.order);
  EXPECT_EQ(BoundNullPlacement::First, alias.null_placement);
  EXPECT_EQ("NOCASE", CollationName(select, alias.collation));
  const auto& alias_expression =
      std::get<BoundAliasReferenceExpression>(select.expression(alias.expression).payload);
  EXPECT_EQ(select.result_columns()[0].expression, alias_expression.target);

  const BoundOrderingTerm& ordinal = select.order_by()[1];
  EXPECT_EQ(1U, ordinal.result_column);
  EXPECT_EQ(SortOrder::Ascending, ordinal.order);
  EXPECT_EQ(BoundNullPlacement::First, ordinal.null_placement);
  EXPECT_EQ("NOCASE", CollationName(select, ordinal.collation));
  EXPECT_TRUE(select.expression(ordinal.expression).properties.has_explicit_collation);

  const BoundOrderingTerm& identical = select.order_by()[2];
  EXPECT_EQ(2U, identical.result_column);
  EXPECT_EQ("NOCASE", CollationName(select, identical.collation));

  const BoundOrderingTerm& unary = select.order_by()[3];
  EXPECT_EQ(0U, unary.result_column);

  const BoundOrderingTerm& large = select.order_by()[4];
  EXPECT_FALSE(large.result_column.has_value());
  EXPECT_EQ(BoundExpressionKind::Literal,
            BoundExpressionKindOf(select.expression(large.expression)));

  ExpectBindError("SELECT Name FROM Items ORDER BY 0", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "1 ORDER BY term out of range - should be between 1 and 1");
  ExpectBindError("SELECT Name FROM Items ORDER BY -1", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "1 ORDER BY term out of range - should be between 1 and 1");
  ExpectBindError("SELECT Name FROM Items ORDER BY 2", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "1 ORDER BY term out of range - should be between 1 and 1");

  const BoundSelect quoted =
      BindOrThrow("SELECT Score AS x,Name AS y FROM Items ORDER BY \"x\"", catalog);
  ASSERT_EQ(1U, quoted.order_by().size());
  EXPECT_EQ(0U, quoted.order_by()[0].result_column);

  const BoundSelect distinct_calls = BindOrThrow(
      "SELECT ifnull(Name,'x'),coalesce(Name,'x') FROM Items "
      "ORDER BY ifnull(Name,'x')",
      catalog);
  ASSERT_EQ(1U, distinct_calls.order_by().size());
  EXPECT_EQ(0U, distinct_calls.order_by()[0].result_column);

  const BoundSelect anonymous = BindOrThrow("SELECT ?,? FROM Items ORDER BY ?", catalog);
  EXPECT_FALSE(anonymous.order_by()[0].result_column.has_value());

  const BoundSelect wildcard = BindOrThrow("SELECT * FROM Items ORDER BY Name", catalog);
  EXPECT_EQ(1U, wildcard.order_by()[0].result_column);
  const BoundSelect explicit_then_wildcard =
      BindOrThrow("SELECT Name,* FROM Items ORDER BY Name", catalog);
  EXPECT_EQ(2U, explicit_then_wildcard.order_by()[0].result_column);

  const BoundSelect signed_ordinals =
      BindOrThrow("SELECT Name,Score FROM Items ORDER BY ++2,-2147483648", catalog);
  EXPECT_EQ(1U, signed_ordinals.order_by()[0].result_column);
  EXPECT_FALSE(signed_ordinals.order_by()[1].result_column.has_value());
  const BoundSelect collated_unary =
      BindOrThrow("SELECT Name,Score FROM Items ORDER BY +(2 COLLATE nocase)", catalog);
  EXPECT_FALSE(collated_unary.order_by()[0].result_column.has_value());

  const BoundSelect normalized =
      BindOrThrow("SELECT abs(Score)+01,Name FROM Items ORDER BY abs(Score)+1", catalog);
  EXPECT_EQ(0U, normalized.order_by()[0].result_column);
  const BoundSelect qualified = BindOrThrow("SELECT Name FROM Items ORDER BY Items.Name", catalog);
  EXPECT_EQ(0U, qualified.order_by()[0].result_column);
  const BoundSelect dqs = BindOrThrow("SELECT \"Name\" FROM Items ORDER BY Name", catalog);
  EXPECT_EQ(0U, dqs.order_by()[0].result_column);
  const BoundSelect dqs_text = BindOrThrow("SELECT 'missing' ORDER BY \"missing\"", catalog);
  EXPECT_EQ(0U, dqs_text.order_by()[0].result_column);

  const BoundSelect real_spelling = BindOrThrow(
      "SELECT abs(Score)+1.0,abs(Score)+1e0 FROM Items ORDER BY abs(Score)+1.0", catalog);
  EXPECT_EQ(0U, real_spelling.order_by()[0].result_column);
  const BoundSelect large_integer_spelling = BindOrThrow(
      "SELECT abs(Score)+2147483648,abs(Score)+02147483648 FROM Items "
      "ORDER BY abs(Score)+2147483648",
      catalog);
  EXPECT_EQ(0U, large_integer_spelling.order_by()[0].result_column);

  ExpectBindError("SELECT Name FROM Items ORDER BY Name COLLATE missing", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
}

TEST(Binder, BindsValuesAndCompoundQueryCores) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect bound = BindOrThrow(
      "VALUES(?1,?2 IS NULL),(?3,?4) "
      "UNION SELECT ?5 AS right_name,?6 COLLATE nocase "
      "ORDER BY right_name COLLATE binary DESC NULLS FIRST LIMIT ?7 OFFSET ?8",
      catalog);

  EXPECT_EQ(8U, bound.parameters().size());
  ASSERT_EQ(2U, bound.query_cores().size());
  ASSERT_EQ(1U, bound.compound_operators().size());
  EXPECT_EQ(CompoundOperator::Union, bound.compound_operators()[0]);

  const auto& values = std::get<BoundValuesCore>(bound.query_cores()[0]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.schedule);
  ASSERT_EQ(2U, values.rows.size());
  ASSERT_EQ(2U, values.result_columns.size());
  EXPECT_EQ("column1", values.result_columns[0].name);
  EXPECT_EQ("column2", values.result_columns[1].name);

  const auto& right = std::get<BoundSelectCore>(bound.query_cores()[1]);
  EXPECT_EQ(SelectQuantifier::Default, right.quantifier);
  EXPECT_EQ(0U, right.source_column_count);
  ASSERT_EQ(2U, right.result_columns.size());
  EXPECT_EQ("right_name", right.result_columns[0].name);

  ASSERT_EQ(2U, bound.compound_collations().size());
  EXPECT_EQ("BINARY", bound.collations()[bound.compound_collations()[0].value()].name);
  EXPECT_EQ("nocase", bound.collations()[bound.compound_collations()[1].value()].name);

  ASSERT_EQ(1U, bound.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{0}, bound.order_by()[0].result_column);
  EXPECT_EQ(SortOrder::Descending, bound.order_by()[0].order);
  EXPECT_EQ(BoundNullPlacement::First, bound.order_by()[0].null_placement);
  EXPECT_EQ("BINARY", bound.collations()[bound.order_by()[0].collation.value()].name);

  ASSERT_NE(nullptr, bound.limit());
  const auto& limit =
      std::get<BoundParameterExpression>(bound.expression(bound.limit()->limit).payload);
  const auto& offset = std::get<BoundParameterExpression>(
      bound.expression(RequiredOptional(bound.limit()->offset)).payload);
  EXPECT_EQ(BoundParameterId{6}, limit.parameter);
  EXPECT_EQ(BoundParameterId{7}, offset.parameter);
}

TEST(Binder, PublishesNativeValuesConstructorChunksAndCaptureBoundaries) {
  const auto singleton = BindOrThrow("SELECT (VALUES(TRUE)) FROM Items", TestCatalog());
  EXPECT_EQ(1U, singleton.query(BoundQueryId{1}).captures.size());
  const auto& single_values = std::get<BoundValuesCore>(
      singleton.query_cores()[singleton.query(BoundQueryId{1}).core_begin]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, single_values.schedule);
  EXPECT_TRUE(single_values.chunks.empty());
  EXPECT_TRUE(singleton.native_values_generation_roots().empty());

  const auto constant = BindOrThrow("SELECT (VALUES(TRUE),(2)) FROM Items", TestCatalog());
  EXPECT_TRUE(constant.query(BoundQueryId{1}).captures.empty());
  const auto& constant_values =
      std::get<BoundValuesCore>(constant.query_cores()[constant.query(BoundQueryId{1}).core_begin]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, constant_values.schedule);
  EXPECT_TRUE(constant_values.chunks.empty());
  const auto constant_roots = constant.native_values_generation_roots();
  ASSERT_EQ(2U, constant_roots.size());
  EXPECT_EQ(constant_values.rows[0][0], constant_roots[0].expression);
  EXPECT_EQ(constant_values.rows[1][0], constant_roots[1].expression);

  const auto ordinary = BindOrThrow("SELECT (VALUES(id),(id+1)) FROM Items", TestCatalog());
  const auto& ordinary_values =
      std::get<BoundValuesCore>(ordinary.query_cores()[ordinary.query(BoundQueryId{1}).core_begin]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, ordinary_values.schedule);
  EXPECT_TRUE(ordinary_values.chunks.empty());
  EXPECT_TRUE(ordinary.native_values_generation_roots().empty());

  const auto mixed = BindOrThrow("SELECT (VALUES(1),(2),(id),(4),(5)) FROM Items", TestCatalog());
  EXPECT_EQ(1U, mixed.query(BoundQueryId{1}).captures.size());
  const auto& values =
      std::get<BoundValuesCore>(mixed.query_cores()[mixed.query(BoundQueryId{1}).core_begin]);
  ASSERT_EQ(3U, values.chunks.size());
  EXPECT_EQ(0U, values.chunks[0].row_begin);
  EXPECT_EQ(2U, values.chunks[0].row_count);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[0].schedule);
  EXPECT_EQ(2U, values.chunks[1].row_begin);
  EXPECT_EQ(1U, values.chunks[1].row_count);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, values.chunks[1].schedule);
  EXPECT_EQ(3U, values.chunks[2].row_begin);
  EXPECT_EQ(2U, values.chunks[2].row_count);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[2].schedule);
  const auto mixed_roots = mixed.native_values_generation_roots();
  const std::array<std::size_t, 4> eager_rows{0, 1, 3, 4};
  ASSERT_EQ(eager_rows.size(), mixed_roots.size());
  for (std::size_t index = 0; index < eager_rows.size(); ++index) {
    EXPECT_EQ(values.rows[eager_rows[index]][0], mixed_roots[index].expression);
  }
}

TEST(Binder, PreservesFallbackValuesBindingAndGenerationBoundaries) {
  const auto catalog = TestCatalog();
  std::string sql = "SELECT (VALUES(8),(id+?1+0x10000000000000000)) AS v FROM Items WHERE v";
  auto bound = BindOrThrow(sql, catalog);
  sql.assign(200U, 'x');
  const auto moved = std::move(bound);
  ASSERT_EQ(3U, moved.query_count());
  ASSERT_EQ(1U, moved.parameters().size());
  for (const BoundQueryId id : {BoundQueryId{1}, BoundQueryId{2}}) {
    const auto& query = moved.query(id);
    const auto& values = std::get<BoundValuesCore>(moved.query_cores()[query.core_begin]);
    ASSERT_EQ(2U, values.rows.size());
    ASSERT_EQ(1U, query.captures.size());
    const auto* capture = std::get_if<BoundSourceCapture>(&query.captures.front());
    ASSERT_NE(nullptr, capture);
    EXPECT_FALSE(capture->value.has_value());
    const auto& addition =
        std::get<BoundBinaryExpression>(moved.expression(values.rows[1][0]).payload);
    const auto* token =
        std::get_if<BoundLiteralTokenExpression>(&moved.expression(addition.right).payload);
    ASSERT_NE(nullptr, token);
    EXPECT_EQ("0x10000000000000000", token->token.bytes());
  }

  const auto required = BindOrThrow("SELECT (VALUES(id),(?1)) FROM Items", catalog);
  ASSERT_EQ(1U, required.query(BoundQueryId{1}).captures.size());
  EXPECT_TRUE(std::get<BoundSourceCapture>(required.query(BoundQueryId{1}).captures.front())
                  .value.has_value());
  const auto metadata = BindOrThrow("SELECT (VALUES(8),(Name)) FROM Items", catalog);
  EXPECT_EQ("TEXT", metadata.result_columns().front().declared_type);

  for (const std::string_view required_value : {
           "SELECT (VALUES(0x10000000000000000),(id)) FROM Items",
           "SELECT (VALUES(8),(id+0x10000000000000000) UNION ALL SELECT 9) FROM Items",
           "SELECT (VALUES(8),(9),(id+0x10000000000000000)) FROM Items",
           "SELECT (VALUES(id),(8),(0x10000000000000000)) FROM Items",
       }) {
    SCOPED_TRACE(required_value);
    ExpectBindError(required_value, catalog, BindErrorCode::InvalidLiteral,
                    "hex literal too big: 0x10000000000000000");
  }
  ExpectBindError("SELECT (VALUES(8),(0x10000000000000000+missing_name)) FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing_name");
  ExpectBindError("SELECT (VALUES(8),(id,9)) FROM Items", catalog, BindErrorCode::ValuesColumnCount,
                  "all VALUES must have the same number of terms");
  ExpectBindError("SELECT (VALUES(8),(abs(id,1))) FROM Items", catalog,
                  BindErrorCode::WrongFunctionArity, "wrong number of arguments to function abs()");
  ExpectBindError("SELECT (VALUES(8),((VALUES('x' COLLATE missing_collation),('y')))) FROM Items",
                  catalog, BindErrorCode::NoSuchCollation,
                  "no such collation sequence: missing_collation");
}

TEST(Binder, RetainsOneCanonicalBindingForPreparedValuesRoots) {
  const auto bound = BindOrThrow("VALUES(abs(-1)),(2)", TestCatalog());
  const auto calls = std::ranges::count_if(bound.expressions(), [](const BoundExpression& value) {
    return std::holds_alternative<BoundScalarCallExpression>(value.payload);
  });
  EXPECT_EQ(1, calls);

  const auto aliased = BindOrThrow(
      "SELECT (VALUES(abs(7)),(8),(9 IS 9),(10)) AS v FROM Items WHERE v", TestCatalog());
  const auto& original =
      std::get<BoundValuesCore>(aliased.query_cores()[aliased.query(BoundQueryId{1}).core_begin]);
  const auto& copied =
      std::get<BoundValuesCore>(aliased.query_cores()[aliased.query(BoundQueryId{2}).core_begin]);
  ASSERT_EQ(2U, original.chunks.size());
  ASSERT_EQ(2U, copied.chunks.size());
  EXPECT_EQ(original.rows, copied.rows);
  const auto roots = aliased.native_values_generation_roots();
  ASSERT_EQ(original.rows.size(), roots.size());
  for (std::size_t index = 0; index < roots.size(); ++index) {
    EXPECT_EQ(original.rows[index][0], roots[index].expression);
  }
  for (std::size_t index = 0; index < original.chunks.size(); ++index) {
    EXPECT_EQ(original.chunks[index].row_begin, copied.chunks[index].row_begin);
    EXPECT_EQ(original.chunks[index].row_count, copied.chunks[index].row_count);
    EXPECT_EQ(original.chunks[index].schedule, copied.chunks[index].schedule);
  }
  EXPECT_EQ(1, std::ranges::count_if(aliased.expressions(), [](const BoundExpression& value) {
              return std::holds_alternative<BoundScalarCallExpression>(value.payload);
            }));
}

TEST(Binder, RetainsGenerationRootsOfUnconsumedValues) {
  struct Case {
    std::string_view sql;
    std::size_t queries;
  };
  const std::array cases{
      Case{"SELECT 1 OR (VALUES(abs(7)),(8))", 2},
      Case{"SELECT 0 AND (VALUES(abs(7)),(8))", 1},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    EXPECT_EQ(test.queries, bound.query_count());
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(2U, roots.size());
    const auto* call =
        std::get_if<BoundScalarCallExpression>(&bound.expression(roots[0].expression).payload);
    ASSERT_NE(nullptr, call);
    EXPECT_EQ("abs", bound.functions()[call->function.value()].name);
    ASSERT_EQ(1U, call->arguments.size());
    EXPECT_EQ(7, std::get<BoundLiteralExpression>(bound.expression(call->arguments[0]).payload)
                     .value.integer_value());
    EXPECT_EQ(8, std::get<BoundLiteralExpression>(bound.expression(roots[1].expression).payload)
                     .value.integer_value());
  }
}

TEST(Binder, RetainsOriginalValuesProducerIdentityAfterQueryPruning) {
  const auto bound =
      BindOrThrow("SELECT 0 AND (VALUES(10,11),(20,21),(30 IS 30,31),(40,41))", TestCatalog());
  ASSERT_EQ(1U, bound.query_count());
  const auto roots = bound.native_values_generation_roots();
  ASSERT_EQ(8U, roots.size());
  EXPECT_NE(roots[0].producer, roots[4].producer);
  for (std::size_t index = 0; index < roots.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(roots[index < 4U ? 0U : 4U].producer, roots[index].producer);
    EXPECT_EQ(index % 2U, roots[index].column);
    EXPECT_EQ(index % 4U < 2U ? BoundValuesGenerationPhase::FirstRow
                              : BoundValuesGenerationPhase::IncomingRow,
              roots[index].phase);
    EXPECT_LT(roots[index].expression.value(), bound.expressions().size());
  }
}

TEST(Binder, RetainsOriginalProducerIdentityAcrossInterleavedConstruction) {
  struct Case {
    std::string_view sql;
    std::vector<std::size_t> first_root;
  };
  const std::array cases{
      Case{"VALUES(1),(2),(0 AND (VALUES(3),(4))),(5)", {0, 0, 2, 2, 0, 0}},
      Case{"SELECT (VALUES(10),(20)) AS a,(VALUES(30),(40)) AS b FROM Items WHERE b>0",
           {0, 0, 2, 2}},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(test.first_root.size(), roots.size());
    EXPECT_NE(roots[0].producer, roots[2].producer);
    for (std::size_t index = 0; index < roots.size(); ++index) {
      SCOPED_TRACE(index);
      EXPECT_EQ(roots[test.first_root[index]].producer, roots[index].producer);
      EXPECT_EQ(0U, roots[index].column);
      EXPECT_EQ(index == test.first_root[index] ? BoundValuesGenerationPhase::FirstRow
                                                : BoundValuesGenerationPhase::IncomingRow,
                roots[index].phase);
    }
  }
}

TEST(Binder, KeepsNativeValuesGenerationOrderAcrossConsumerBindingAndSpeculation) {
  struct Case {
    std::string_view sql;
    std::vector<std::int64_t> expected;
  };
  const std::array cases{
      Case{"SELECT (VALUES(10),(20)) AS a,(VALUES(30),(40)) AS b FROM Items WHERE b>0",
           {10, 20, 30, 40}},
      Case{"SELECT (VALUES(1),(2)) AS x FROM Items "
           "UNION ALL SELECT (VALUES(3),(4)) AS y FROM Items ORDER BY y",
           {1, 2, 3, 4}},
      Case{"VALUES(1),(2),(1 OR (VALUES(3),(4))),(5)", {1, 2, 3, 4}},
      Case{"VALUES(1),(2),(0 AND (VALUES(3),(4))),(5)", {1, 2, 3, 4, 0, 5}},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(test.expected.size(), roots.size());
    for (std::size_t index = 0; index < roots.size(); ++index) {
      SCOPED_TRACE(index);
      ASSERT_LT(roots[index].expression.value(), bound.expressions().size());
      const auto* literal =
          std::get_if<BoundLiteralExpression>(&bound.expression(roots[index].expression).payload);
      ASSERT_NE(nullptr, literal);
      EXPECT_EQ(test.expected[index], literal->value.integer_value());
    }
  }
}

TEST(StatementBinder, RetainsPreparedValuesRootsAcrossCommonOwnerMoves) {
  const std::array cases{
      "SELECT 0 AND (VALUES(abs(7)),(8))",
      "INSERT INTO Items(id,Score) VALUES(1,1 OR (VALUES(abs(7)),(8)))",
      "UPDATE Items SET Score=0 WHERE 0 AND (VALUES(abs(7)),(8))",
      "DELETE FROM Items WHERE 1 OR (VALUES(abs(7)),(8))",
  };
  const auto catalog = TestCatalog();
  for (const auto sql : cases) {
    SCOPED_TRACE(sql);
    auto statement = BindStatementOrThrow(sql, catalog);
    const auto* original = BoundStatementQueryOwner(statement);
    ASSERT_NE(nullptr, original);
    const auto roots = original->native_values_generation_roots();
    ASSERT_EQ(2U, roots.size());
    auto moved = std::move(statement);
    const auto* owner = BoundStatementQueryOwner(moved);
    ASSERT_NE(nullptr, owner);
    EXPECT_EQ(roots.data(), owner->native_values_generation_roots().data());
    const auto* call =
        std::get_if<BoundScalarCallExpression>(&owner->expression(roots[0].expression).payload);
    ASSERT_NE(nullptr, call);
    EXPECT_EQ("abs", owner->functions()[call->function.value()].name);
    EXPECT_EQ(8, std::get<BoundLiteralExpression>(owner->expression(roots[1].expression).payload)
                     .value.integer_value());
  }
}

TEST(Binder, RetainsDistinctEagerValuesCohortsWithTheSameSchedule) {
  struct Case {
    std::string_view sql;
    std::size_t cohorts;
  };
  const std::array cases{
      Case{"VALUES(7),(8),(9 IS 9),(10)", 2},
      Case{"VALUES(7),(8),(9 IS 9),(10),(11 IS 11),(12)", 3},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    const auto& values = std::get<BoundValuesCore>(bound.query_cores().front());
    ASSERT_EQ(test.cohorts * 2U, values.rows.size());
    ASSERT_EQ(test.cohorts, values.chunks.size());
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(values.rows.size(), roots.size());
    for (std::size_t index = 0; index < roots.size(); ++index) {
      EXPECT_EQ(values.rows[index][0], roots[index].expression);
    }
    for (std::size_t index = 0; index < values.chunks.size(); ++index) {
      SCOPED_TRACE(index);
      EXPECT_EQ(index * 2U, values.chunks[index].row_begin);
      EXPECT_EQ(2U, values.chunks[index].row_count);
      EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[index].schedule);
    }
  }
}

TEST(Binder, RetainsIncomingLikelihoodFunctionsInsteadOfAliasCarriers) {
  const auto bound = BindOrThrow(
      "VALUES(likely(1),unlikely(2),likelihood(3,0.25)),"
      "(likely(4),unlikely(5),likelihood(6,99))",
      TestCatalog());
  const auto cores = bound.query_cores();
  const auto& values = std::get<BoundValuesCore>(cores.front());
  ASSERT_EQ(2U, values.rows.size());
  const std::array probabilities{0.9375, 0.0625, 0.25};
  for (std::size_t row_index = 0; row_index < values.rows.size(); ++row_index) {
    SCOPED_TRACE(row_index);
    const auto& row = values.rows[row_index];
    ASSERT_EQ(3U, row.size());
    for (std::size_t column = 0; column < row.size(); ++column) {
      SCOPED_TRACE(column);
      const auto& expression = bound.expression(row[column]);
      const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&expression.payload);
      ASSERT_NE(nullptr, likelihood);
      EXPECT_EQ(row_index == 0U, likelihood->probability.has_value());
      if (row_index == 0U) {
        ASSERT_TRUE(likelihood->probability.has_value());
        EXPECT_DOUBLE_EQ(probabilities[column], *likelihood->probability);
      }
      EXPECT_EQ(BoundTruthHint::None, expression.properties.truth_hint);
      EXPECT_FALSE(expression.properties.has_subquery_flag);
    }
  }
}

TEST(Binder, PreservesValuesConstructorDiagnosticsAgainstParameterOrder) {
  struct Case {
    std::string_view sql;
    BindErrorCode code;
  };
  const std::array cases{
      Case{"SELECT (VALUES(min('a' COLLATE missing,'b')),(2)),?0", BindErrorCode::NoSuchCollation},
      Case{"SELECT ?0,(VALUES(min('a' COLLATE missing,'b')),(2))",
           BindErrorCode::InvalidVariableNumber},
      Case{"SELECT missing_name,(VALUES(min('a' COLLATE missing,'b')),(2))",
           BindErrorCode::NoSuchCollation},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rejected = BindSelectStatement(ParseTree(test.sql), TestCatalog());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(test.code, rejected.error().code);
  }
}

TEST(Binder, PublishesSetThenOrderMetadataFromTheRightmostCore) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect ordinary = BindOrThrow(
      "SELECT id,'left' FROM Items "
      "UNION SELECT Score,Name FROM Items "
      "ORDER BY 2",
      catalog);
  ASSERT_EQ(2U, ordinary.result_columns().size());
  EXPECT_EQ("id", ordinary.result_columns()[0].name);
  EXPECT_EQ("'left'", ordinary.result_columns()[1].name);
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, ordinary.result_columns()[0].declared_type);
  EXPECT_EQ(std::nullopt, ordinary.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, ordinary.result_columns()[0].affinity);
  EXPECT_EQ(TypeAffinity::None, ordinary.result_columns()[1].affinity);

  const BoundSelect set_then_order = BindOrThrow(
      "SELECT id,'left' FROM Items "
      "UNION SELECT Score,Name FROM Items "
      "ORDER BY 2 COLLATE binary",
      catalog);
  ASSERT_EQ(2U, set_then_order.result_columns().size());
  EXPECT_EQ("id", set_then_order.result_columns()[0].name);
  EXPECT_EQ("'left'", set_then_order.result_columns()[1].name);
  EXPECT_EQ(std::optional<std::string>{"REAL"}, set_then_order.result_columns()[0].declared_type);
  EXPECT_EQ(std::optional<std::string>{"TEXT"}, set_then_order.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Real, set_then_order.result_columns()[0].affinity);
  EXPECT_EQ(TypeAffinity::Text, set_then_order.result_columns()[1].affinity);

  const auto& left = std::get<BoundSelectCore>(set_then_order.query_cores().front());
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, left.result_columns[0].declared_type);
  EXPECT_EQ(std::nullopt, left.result_columns[1].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, left.result_columns[0].affinity);
  EXPECT_EQ(TypeAffinity::None, left.result_columns[1].affinity);
}

TEST(Binder, ClassifiesValuesSchedulesAndBindsDistinctCores) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect eager = BindOrThrow("VALUES(?1,abs(?2)),(?3,?4)", catalog);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager,
            std::get<BoundValuesCore>(eager.query_cores()[0]).schedule);

  const BoundSelect truth = BindOrThrow("VALUES(?1 IS NULL),(2)", catalog);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager,
            std::get<BoundValuesCore>(truth.query_cores()[0]).schedule);

  constexpr std::array<ScalarFunction, 1> kFunctions{
      ScalarFunction{"volatile_value", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None, StubScalar},
  };
  const FunctionRegistry registry{kFunctions};
  const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  const BoundSelect nondeterministic = BindOrThrow("VALUES(volatile_value()),(2)", catalog,
                                                   BindEnvironment{registry, collations, 17});
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered,
            std::get<BoundValuesCore>(nondeterministic.query_cores()[0]).schedule);

  const BoundSelect distinct = BindOrThrow("SELECT DISTINCT Name FROM Items", catalog);
  ASSERT_EQ(1U, distinct.query_cores().size());
  EXPECT_EQ(SelectQuantifier::Distinct,
            std::get<BoundSelectCore>(distinct.query_cores()[0]).quantifier);
}

TEST(Binder, IsolatesCompoundSourceScopesAndPublishesGlobalCollations) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect sources =
      BindOrThrow("SELECT Name FROM Items UNION SELECT Score FROM Items", catalog);
  ASSERT_EQ(2U, sources.query_cores().size());
  const auto& left = std::get<BoundSelectCore>(sources.query_cores()[0]);
  const auto& right = std::get<BoundSelectCore>(sources.query_cores()[1]);
  EXPECT_EQ(0U, left.source_column_begin);
  EXPECT_EQ(5U, left.source_column_count);
  EXPECT_EQ(5U, right.source_column_begin);
  EXPECT_EQ(5U, right.source_column_count);
  const auto& left_column = std::get<BoundColumnExpression>(
      sources.expression(left.result_columns[0].expression).payload);
  const auto& right_column = std::get<BoundColumnExpression>(
      sources.expression(right.result_columns[0].expression).payload);
  EXPECT_EQ(BoundSourceColumnId{1}, left_column.column);
  EXPECT_EQ(BoundSourceColumnId{7}, right_column.column);

  ExpectBindError("SELECT Name FROM Items UNION SELECT missing FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");

  const BoundSelect late = BindOrThrow("SELECT 'a' UNION SELECT 'A' COLLATE nocase", catalog);
  ASSERT_EQ(1U, late.compound_collations().size());
  EXPECT_EQ("nocase", late.collations()[late.compound_collations()[0].value()].name);

  const BoundSelect explicit_binary =
      BindOrThrow("SELECT 'a' COLLATE binary UNION SELECT 'A' COLLATE nocase", catalog);
  ASSERT_EQ(1U, explicit_binary.compound_collations().size());
  EXPECT_EQ("binary",
            explicit_binary.collations()[explicit_binary.compound_collations()[0].value()].name);

  const BoundSelect unused =
      BindOrThrow("SELECT 'a' COLLATE missing UNION ALL SELECT 'b'", catalog);
  EXPECT_EQ("missing", unused.collations()[unused.compound_collations()[0].value()].name);
  static_cast<void>(
      BindOrThrow("SELECT 1,'a' COLLATE missing UNION ALL SELECT 2,'b' ORDER BY 1", catalog));
  ExpectBindError("SELECT DISTINCT 'a' COLLATE missing", catalog, BindErrorCode::NoSuchCollation,
                  "no such collation sequence: missing");
  ExpectBindError("SELECT DISTINCT 'a' COLLATE missing ORDER BY no_match", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: no_match");
  ExpectBindError("SELECT 'a' COLLATE missing UNION SELECT 'b'", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT 'a' COLLATE missing UNION SELECT 'b' ORDER BY no_match", catalog,
                  BindErrorCode::CompoundOrderByTerm,
                  "1 ORDER BY term does not match any column in the result set");
}

TEST(Binder, PreservesNativeExpressionIdentityAcrossCompoundOrderingCandidates) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect bound =
      BindOrThrow("SELECT 7.0 AS a,2 AS b UNION ALL SELECT 3,7.00 ORDER BY 7.00", catalog);
  ASSERT_EQ(1U, bound.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{1}, bound.order_by()[0].result_column);

  const BoundSelect same_core =
      BindOrThrow("SELECT 7.0 AS a,7.00 AS b UNION ALL SELECT 3,8 ORDER BY 7.00", catalog);
  EXPECT_EQ(std::optional<std::size_t>{1}, same_core.order_by()[0].result_column);
}

TEST(Binder, RetainsNativeLeafAndSpecialFormIdentity) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT 7.0 UNION ALL SELECT 8.0 ORDER BY 7.00",
           "SELECT 7e0 UNION ALL SELECT 8e0 ORDER BY 7E0",
           "SELECT abs(2147483648) UNION ALL SELECT 9 ORDER BY abs(02147483648)",
           "SELECT abs(TRUE) UNION ALL SELECT 2 ORDER BY abs(1)",
           "SELECT abs(TRUE) UNION ALL SELECT 2 ORDER BY abs(true)",
           "SELECT x'aa' UNION ALL SELECT x'bb' ORDER BY X'aa'",
           "SELECT x'aa' UNION ALL SELECT x'bb' ORDER BY x'AA'",
           "SELECT ?1 UNION ALL SELECT ?2 ORDER BY ?01",
           "SELECT ifnull(NULL,7) UNION ALL SELECT 8 ORDER BY coalesce(NULL,7)",
           "SELECT iif(1,7,8) UNION ALL SELECT 9 ORDER BY if(1,7,8)",
           "SELECT abs(DISTINCT 7) UNION ALL SELECT 8 ORDER BY abs(7)",
           "SELECT likelihood(7.0,0.5) UNION ALL SELECT 8.0 ORDER BY likelihood(7.0,0.50)",
           "SELECT -9223372036854775808 UNION ALL SELECT 1 ORDER BY -09223372036854775808",
           "SELECT -9223372036854775808 UNION ALL SELECT 1 ORDER BY 0x8000000000000000",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::CompoundOrderByTerm,
                    "1 ORDER BY term does not match any column in the result set");
  }
  for (const std::string_view sql : {
           "SELECT abs(07_0) UNION ALL SELECT 80 ORDER BY abs(7_0)",
           "SELECT abs(2147_483648) UNION ALL SELECT 9 ORDER BY abs(2147483648)",
           "SELECT 7_0.0 UNION ALL SELECT 80.0 ORDER BY 70.0",
           "SELECT ABS(7.0) UNION ALL SELECT 8.0 ORDER BY abs(7.0)",
           "SELECT abs(7 IS NULL) UNION ALL SELECT 1 ORDER BY abs(0)",
           "SELECT abs(7 IN ()) UNION ALL SELECT 1 ORDER BY abs(false)",
           "SELECT 7 IN (1) UNION ALL SELECT 1 ORDER BY 7=+1",
           "SELECT -9223372036854775808 UNION ALL SELECT 1 ORDER BY -((9223372036854775808))",
           "SELECT 7.0 COLLATE binary UNION ALL SELECT 8.0 ORDER BY 7.0 COLLATE nocase",
           "SELECT abs(TRUE) FROM Items UNION ALL SELECT abs(id) FROM Items ORDER BY abs(true)",
           "SELECT abs('missing') UNION ALL SELECT 8 ORDER BY abs(\"missing\")",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    ASSERT_EQ(1U, bound.order_by().size());
    EXPECT_EQ(std::optional<std::size_t>{0}, bound.order_by()[0].result_column);
  }
}

TEST(Binder, SharesNativeIdentityAcrossOrderingGroupingAndAggregateReuse) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect aggregates =
      BindOrThrow("SELECT sum(7.0),sum(7.00),sum(7.0) FROM Items", catalog);
  EXPECT_EQ(2U, aggregates.aggregate_invocations().size());
  const BoundSelect column_aggregates =
      BindOrThrow("SELECT sum(TRUE),sum(true) FROM Items", catalog);
  EXPECT_EQ(1U, column_aggregates.aggregate_invocations().size());

  const BoundSelect ordered = BindOrThrow("SELECT abs(7.0) FROM Items ORDER BY abs(7.00)", catalog);
  EXPECT_FALSE(ordered.order_by()[0].result_column.has_value());
  const BoundSelect grouped = BindOrThrow("SELECT abs(7.0) FROM Items GROUP BY abs(7.00)", catalog);
  const auto& grouped_core = std::get<BoundSelectCore>(grouped.query_cores().front());
  ASSERT_TRUE(grouped_core.aggregate.has_value());
  EXPECT_FALSE(grouped_core.aggregate->group_by[0].result_column.has_value());
  const BoundSelect column_ordered =
      BindOrThrow("SELECT abs(TRUE) FROM Items ORDER BY abs(true)", catalog);
  EXPECT_EQ(std::optional<std::size_t>{0}, column_ordered.order_by()[0].result_column);
  const BoundSelect signed_alias = BindOrThrow(
      "SELECT 9223372036854775808 AS x,-9223372036854775808 AS y "
      "FROM Items ORDER BY -x",
      catalog);
  EXPECT_EQ(std::optional<std::size_t>{1}, signed_alias.order_by()[0].result_column);
}

TEST(Binder, PreservesNativeIdentityAfterRetiringParserInputsAndMovingTheBoundOwner) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  std::string sql = "SELECT 7.0,7.00,7.0";
  BoundSelect bound = BindOrThrow(sql, catalog);
  sql.assign(sql.size(), 'x');
  BoundSelect moved = std::move(bound);
  const auto results = moved.result_columns();
  ASSERT_EQ(3U, results.size());

  const auto same =
      NativeBoundExpressionsEquivalent(moved, results[0].expression, results[2].expression);
  ASSERT_TRUE(same.has_value());
  EXPECT_TRUE(*same);
  const auto different =
      NativeBoundExpressionsEquivalent(moved, results[0].expression, results[1].expression);
  ASSERT_TRUE(different.has_value());
  EXPECT_FALSE(*different);
}

TEST(Binder, ComparesPublishedNativeFormsWithoutRebindingOrLosingShortSourceStorage) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  constexpr std::array cases{
      std::pair{std::string_view{"SELECT .5,.5"}, true},
      std::pair{std::string_view{"SELECT abs(07_0),abs(7_0)"}, true},
      std::pair{std::string_view{"SELECT ?1,?1"}, true},
      std::pair{std::string_view{"SELECT ?1,?01"}, false},
      std::pair{std::string_view{"SELECT abs(TRUE),abs(true)"}, false},
      std::pair{std::string_view{"SELECT abs(TRUE),abs(true) FROM Items"}, true},
      std::pair{std::string_view{"SELECT coalesce(NULL,7),ifnull(NULL,7)"}, false},
      std::pair{std::string_view{"SELECT iif(1,7,8),if(1,7,8)"}, false},
      std::pair{std::string_view{"SELECT abs(DISTINCT 7),abs(7)"}, false},
      std::pair{std::string_view{"SELECT likelihood(7.0,0.5),likelihood(7.0,0.50)"}, false},
      std::pair{std::string_view{"SELECT -9223372036854775808,-((9223372036854775808))"}, true},
      std::pair{std::string_view{"SELECT abs(7 IS NULL),abs(0)"}, true},
      std::pair{std::string_view{"SELECT 7 IN (),false"}, true},
      std::pair{std::string_view{"SELECT 7.0 COLLATE binary,7.0"}, false},
      std::pair{std::string_view{"SELECT sum(Score),sum(Score) FROM Items"}, true},
      std::pair{std::string_view{"SELECT sum(7.0),sum(7.00) FROM Items"}, false},
      std::pair{std::string_view{"SELECT (SELECT 7),(SELECT 7)"}, false},
  };
  for (const auto& [sql, expected] : cases) {
    SCOPED_TRACE(sql);
    std::string input{sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    BoundSelect moved = std::move(original);
    BoundSelect owner = std::move(moved);
    EXPECT_EQ(sql, owner.source().bytes());
    const auto results = owner.result_columns();
    ASSERT_EQ(2U, results.size());
    const auto compared =
        NativeBoundExpressionsEquivalent(owner, results[0].expression, results[1].expression);
    ASSERT_TRUE(compared.has_value());
    EXPECT_EQ(expected, *compared);
  }
}

TEST(Binder, SharesPublishedNativeIdentityWithTheMovedMutationOwner) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  std::string sql = "UPDATE Items SET Score=7.0,Score=7.0,Name=7.00";
  BoundStatement statement = BindStatementOrThrow(sql, catalog);
  sql.assign(sql.size(), 'x');
  BoundStatement moved = std::move(statement);
  const auto& update = std::get<BoundUpdate>(moved);
  const BoundSelect* owner = update.query_owner();
  ASSERT_NE(nullptr, owner);
  const auto assignments = update.assignments();
  ASSERT_EQ(3U, assignments.size());
  EXPECT_FALSE(assignments[0].effective);
  EXPECT_TRUE(std::holds_alternative<BoundLiteralTokenExpression>(
      owner->expression(assignments[0].expression).payload));
  const auto same = NativeBoundExpressionsEquivalent(*owner, assignments[0].expression,
                                                     assignments[1].expression);
  ASSERT_TRUE(same.has_value());
  EXPECT_TRUE(*same);
  const auto different = NativeBoundExpressionsEquivalent(*owner, assignments[1].expression,
                                                          assignments[2].expression);
  ASSERT_TRUE(different.has_value());
  EXPECT_FALSE(*different);
}

TEST(Binder, RejectsInvalidNativeComparisonOperandsWithoutRetiringTheValidOwner) {
  BoundSelect original = BindOrThrow("SELECT .5", TestCatalog());
  BoundSelect owner = std::move(original);
  const BoundExpressionId valid = owner.result_columns().front().expression;
  const BoundExpressionId invalid{std::numeric_limits<std::uint32_t>::max()};
  for (const auto& operands : {std::pair{invalid, valid}, std::pair{valid, invalid}}) {
    const auto rejected = NativeBoundExpressionsEquivalent(owner, operands.first, operands.second);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::InvalidInput, rejected.error().code);
  }
  const auto moved_from = NativeBoundExpressionsEquivalent(original, valid, valid);
  ASSERT_FALSE(moved_from.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, moved_from.error().code);
  const auto recovered = NativeBoundExpressionsEquivalent(owner, valid, valid);
  ASSERT_TRUE(recovered.has_value());
  EXPECT_TRUE(*recovered);
}

TEST(Binder, MatchesGeneratedIntegersWithoutCoercingNativeLiteralIdentity) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    std::int32_t value;
    bool expected;
  };
  constexpr std::array cases{
      Case{"SELECT 0", 0, true},
      Case{"SELECT 00", 0, true},
      Case{"SELECT 0_0", 0, true},
      Case{"SELECT 0x0", 0, true},
      Case{"SELECT (0)", 0, true},
      Case{"SELECT 7_0", 70, true},
      Case{"SELECT 2147483647", std::numeric_limits<std::int32_t>::max(), true},
      Case{"SELECT 0x7fffffff", std::numeric_limits<std::int32_t>::max(), true},
      Case{"SELECT 2147483648", std::numeric_limits<std::int32_t>::max(), false},
      Case{"SELECT -2147483648", std::numeric_limits<std::int32_t>::min(), false},
      Case{"SELECT 0xffffffffffffffff", -1, false},
      Case{"SELECT -9223372036854775808", std::numeric_limits<std::int32_t>::min(), false},
      Case{"SELECT 0", 1, false},
      Case{"SELECT 0.0", 0, false},
      Case{"SELECT FALSE", 0, false},
      Case{"SELECT TRUE", 1, false},
      Case{"SELECT TRUE FROM Items", 1, false},
      Case{"SELECT '0'", 0, false},
      Case{"SELECT X'30'", 0, false},
      Case{"SELECT +0", 0, false},
      Case{"SELECT -0", 0, false},
      Case{"SELECT 0 COLLATE binary", 0, false},
      Case{"SELECT likelihood(0,0.5)", 0, false},
      Case{"SELECT ?1", 0, false},
      Case{"SELECT abs(0)", 0, false},
      Case{"SELECT NULL", 0, false},
      Case{"SELECT (SELECT 0)", 0, false},
      Case{"SELECT 7 IS NULL", 0, true},
      Case{"SELECT 7 IN ()", 0, false},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    std::string input{test.sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    BoundSelect owner = std::move(original);
    const auto results = owner.result_columns();
    ASSERT_EQ(1U, results.size());
    const auto matched =
        NativeBoundExpressionMatchesInteger(owner, results.front().expression, test.value);
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(test.expected, *matched);
  }
}

TEST(Binder, RetainsGeneratedIntegerIdentityAcrossAliasesAndMutationOwnerMoves) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  constexpr std::array aliases{
      std::pair{std::string_view{"SELECT 0 AS x FROM Items WHERE x"}, true},
      std::pair{std::string_view{"SELECT 0.0 AS x FROM Items WHERE x"}, false},
      std::pair{std::string_view{"SELECT Score AS x FROM Items WHERE x"}, false},
  };
  for (const auto& [sql, expected] : aliases) {
    SCOPED_TRACE(sql);
    std::string input{sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    BoundSelect owner = std::move(original);
    ASSERT_TRUE(owner.where_expression().has_value());
    const auto matched = NativeBoundExpressionMatchesInteger(owner, *owner.where_expression(), 0);
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(expected, *matched);
  }

  std::string sql = "UPDATE Items SET Score=0,Score=0,Name=0.0";
  BoundStatement statement = BindStatementOrThrow(sql, catalog);
  sql.assign(sql.size(), 'x');
  BoundStatement moved = std::move(statement);
  const auto& update = std::get<BoundUpdate>(moved);
  const BoundSelect* owner = update.query_owner();
  ASSERT_NE(nullptr, owner);
  const auto assignments = update.assignments();
  ASSERT_EQ(3U, assignments.size());
  ASSERT_TRUE(std::holds_alternative<BoundLiteralTokenExpression>(
      owner->expression(assignments[0].expression).payload));
  for (std::size_t index = 0; index < assignments.size(); ++index) {
    const auto matched =
        NativeBoundExpressionMatchesInteger(*owner, assignments[index].expression, 0);
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(index < 2U, *matched);
  }
}

TEST(Binder, RejectsInvalidGeneratedIntegerComparisonsWithoutRetiringTheOwner) {
  BoundSelect original = BindOrThrow("SELECT 0", TestCatalog());
  BoundSelect owner = std::move(original);
  const BoundExpressionId valid = owner.result_columns().front().expression;
  const BoundExpressionId invalid{std::numeric_limits<std::uint32_t>::max()};
  const auto rejected = NativeBoundExpressionMatchesInteger(owner, invalid, 0);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, rejected.error().code);
  const auto moved_from = NativeBoundExpressionMatchesInteger(original, valid, 0);
  ASSERT_FALSE(moved_from.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, moved_from.error().code);
  const auto recovered = NativeBoundExpressionMatchesInteger(owner, valid, 0);
  ASSERT_TRUE(recovered.has_value());
  EXPECT_TRUE(*recovered);
}

TEST(Binder, ResolvesNativeEagerSourceColumnsBeforeValueChecks) {
  const auto bound = BindSelectStatement(ParseTree("VALUES(7,30),(8,20) UNION ALL SELECT 2,40 "
                                                   "ORDER BY \"2-ROW VALUES CLAUSE\".column2,1"),
                                         TestCatalog());
  ASSERT_TRUE(bound.has_value()) << bound.error().detail;
  ASSERT_EQ(2U, bound->order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{1}, bound->order_by()[0].result_column);
  EXPECT_EQ(std::optional<std::size_t>{0}, bound->order_by()[1].result_column);
  EXPECT_TRUE(bound->source_columns().empty());

  struct Case {
    std::string_view sql;
    std::size_t column;
  };
  const auto catalog = TestCatalog();
  for (const Case& test : {
           Case{"VALUES(7,30),(8,20),(9,10) UNION ALL SELECT 2,40 "
                "ORDER BY \"3-ROW VALUES CLAUSE\".column2",
                1},
           Case{"VALUES(7,30),(8,20) UNION ALL SELECT 2,40 "
                "ORDER BY \"*\".\"2-row values clause\".CoLuMn2",
                1},
           Case{"VALUES(7),(8) UNION ALL SELECT 9 "
                "ORDER BY (\"2-ROW VALUES CLAUSE\".column1) COLLATE NOCASE DESC",
                0},
           Case{"VALUES(7,30),(8,20),(9 IS 9,10),(10,40),(11,50) "
                "UNION ALL SELECT 2,60 ORDER BY \"3-ROW VALUES CLAUSE\".column2",
                1},
           Case{"VALUES(7,30),(8,20),(9 IS 9,10),(10,40),(11 IS 11,50),(12,60) "
                "UNION ALL SELECT 2,70 ORDER BY \"2-ROW VALUES CLAUSE\".column2",
                1},
           Case{"VALUES(7,3),(8,4),(9 IS 9,5),(10,6) "
                "UNION ALL SELECT 2 AS column1,2+1 ORDER BY column1+1,1",
                1},
       }) {
    SCOPED_TRACE(test.sql);
    const BoundSelect selected = BindOrThrow(test.sql, catalog);
    ASSERT_FALSE(selected.order_by().empty());
    EXPECT_EQ(std::optional{test.column}, selected.order_by()[0].result_column);
    EXPECT_TRUE(selected.source_columns().empty());
    EXPECT_EQ(1U, selected.query_count());
  }
  for (const std::string_view sql : {
           "VALUES(7) UNION ALL SELECT 8 ORDER BY \"1-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8),(9) UNION ALL SELECT 2 ORDER BY \"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY main.\"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY temp.\"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\".rowid",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\"._rowid_",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY +\"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY likely(\"2-ROW VALUES CLAUSE\".column1)",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY abs(\"2-ROW VALUES CLAUSE\".column1)",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\".column1+0",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY (SELECT \"2-ROW VALUES CLAUSE\".column1)",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::CompoundOrderByTerm,
                    "1 ORDER BY term does not match any column in the result set");
  }
  for (const std::string_view sql : {
           "VALUES(7),(8) UNION ALL SELECT 9 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1 COLLATE missing_collation",
           "VALUES('b' COLLATE missing_collation),('A') UNION ALL SELECT 'x' "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchCollation,
                    "no such collation sequence: missing_collation");
  }
}

TEST(Binder, RetiresEagerComparisonSourcesAcrossNestedCopies) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT (VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM Items o WHERE v",
           "SELECT EXISTS(VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM Items o WHERE v",
       }) {
    SCOPED_TRACE(sql);
    std::string input{sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    const BoundSelect moved = std::move(original);
    EXPECT_EQ(sql, moved.source().bytes());
    ASSERT_EQ(3U, moved.query_count());
    ASSERT_EQ(1U, moved.table_sources().size());
    ASSERT_EQ(5U, moved.source_columns().size());
    for (const BoundSourceColumn& column : moved.source_columns()) {
      EXPECT_EQ(moved.table_sources()[0].id, column.source);
    }
    for (const BoundQueryId child : {BoundQueryId{1}, BoundQueryId{2}}) {
      EXPECT_EQ(std::optional{BoundQueryId{0}}, moved.query(child).parent);
      EXPECT_FALSE(moved.query(child).captures.empty());
    }
  }
  ExpectBindError(
      "SELECT (VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 ORDER BY o.id) FROM Items o", catalog,
      BindErrorCode::CompoundOrderByTerm,
      "1 ORDER BY term does not match any column in the result set");
}

TEST(Binder, ResolvesCompoundNamesThroughTheirNativeOutputTerms) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    std::size_t column;
  };
  const std::array cases{
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 1},
      Case{R"(VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY "COLUMN1")", 1},
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1 COLLATE NOCASE DESC", 1},
      Case{R"(SELECT 7,3 UNION ALL SELECT 2,9 AS "7" ORDER BY "7")", 1},
      Case{R"(SELECT 5+2,3 UNION ALL SELECT 2,9 AS "5+2" ORDER BY "5+2")", 1},
      Case{R"(SELECT "y",3 UNION ALL SELECT "x",9 AS y ORDER BY y)", 1},
      Case{R"(SELECT "y",3 UNION ALL SELECT "x",9 AS y ORDER BY "y")", 0},
      Case{"SELECT 7 AS column1,3 UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 0},
      Case{"VALUES(7,3),(8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 0},
      Case{"VALUES(7,3),(8 IS 8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 1},
      Case{"VALUES(7,3),(8 IS 8,4),(9,5) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 0},
      Case{R"(VALUES(7,'column1'),(8 IS 8,'z'),(9,'a') )"
           R"(UNION ALL SELECT 2,'b' AS column1 ORDER BY "column1")",
           1},
      Case{"VALUES(7),(8 IS 8) UNION ALL SELECT 9 ORDER BY (8 IS 8)", 0},
      Case{"VALUES(1),(2) UNION ALL SELECT abs(7) ORDER BY abs(7)", 0},
      Case{"SELECT a.* FROM Items a,Items b "
           "UNION ALL SELECT 9,'x',9,'last',0 AS id ORDER BY id",
           0},
      Case{"SELECT a.id,a.Name FROM Items a,Items b "
           "UNION ALL SELECT 9,'x' AS id ORDER BY id",
           1},
      Case{"SELECT id,Name FROM Items UNION ALL SELECT 9,'x' AS id ORDER BY id", 0},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const BoundSelect bound = BindOrThrow(test.sql, catalog);
    ASSERT_EQ(1U, bound.order_by().size());
    EXPECT_EQ(std::optional{test.column}, bound.order_by()[0].result_column);
  }

  for (const std::string_view sql : {
           "VALUES(7,3) UNION ALL SELECT 2,9 ORDER BY column1",
           R"(VALUES(7,3) UNION ALL SELECT 2,9 ORDER BY "column1")",
           "VALUES(abs(7)),(8) UNION ALL SELECT 9 ORDER BY abs(7)",
           "SELECT a.id FROM Items a,Items b UNION ALL SELECT 8 ORDER BY id",
           "SELECT (SELECT o.id UNION ALL SELECT 0 ORDER BY id) FROM Items o",
           "SELECT (SELECT o.id+1 UNION ALL SELECT 0 ORDER BY o.id+1) FROM Items o",
           "SELECT (VALUES(o.id),(o.Name) UNION ALL SELECT 0 ORDER BY id) FROM Items o",
           "SELECT (SELECT 1) UNION ALL SELECT (SELECT 2) ORDER BY (SELECT 1)",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::CompoundOrderByTerm,
                    "1 ORDER BY term does not match any column in the result set");
  }

  for (const bool exists : {false, true}) {
    SCOPED_TRACE(exists);
    BoundSelect original = [&] {
      const std::string sql =
          exists ? "SELECT EXISTS(VALUES(o.id,'column1'),(8 IS 8,'z'),(?1,'a') "
                   "UNION ALL SELECT ?2,'b' AS id ORDER BY id) AS v FROM Items o WHERE v"
                 : "SELECT (VALUES(o.id),(8 IS 8),(?1) "
                   "UNION ALL SELECT ?2 AS id ORDER BY id) AS v FROM Items o WHERE v";
      return BindOrThrow(sql, catalog);
    }();
    const BoundSelect moved = std::move(original);
    ASSERT_EQ(3U, moved.query_count());
    ASSERT_EQ(2U, moved.parameters().size());
    for (const BoundQueryId id : {BoundQueryId{1}, BoundQueryId{2}}) {
      const BoundQuery& query = moved.query(id);
      EXPECT_EQ(std::optional{BoundQueryId{0}}, query.parent);
      EXPECT_FALSE(query.captures.empty());
      ASSERT_EQ(exists ? 0U : 1U, query.order_by.size());
      if (!exists) {
        EXPECT_EQ(std::optional<std::size_t>{0}, query.order_by[0].result_column);
      }
      ASSERT_EQ(exists ? 2U : 1U, query.output_columns.size());
      EXPECT_EQ("column1", query.output_columns[0].name);
      const auto& values = std::get<BoundValuesCore>(moved.query_cores()[query.core_begin]);
      ASSERT_EQ(3U, values.rows.size());
      ASSERT_EQ(2U, values.chunks.size());
      EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, values.chunks[0].schedule);
      EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[1].schedule);
    }
  }
}

TEST(Binder, ResolvesExpressionAliasesThroughCanonicalResultNames) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    std::size_t column;
  };
  const std::array cases{
      Case{"SELECT 7 AS true,7+0 UNION ALL SELECT true+0,9 ORDER BY true+0", 1},
      Case{"SELECT 7 AS false,7+0 UNION ALL SELECT false+0,9 ORDER BY false+0", 1},
      Case{R"(SELECT 7 AS x,7+0 UNION ALL SELECT 2,9 ORDER BY "X"+0)", 1},
      Case{"SELECT 7 AS x,3 AS x,7+1 UNION ALL SELECT 2,9,1 ORDER BY x+1", 2},
      Case{"SELECT ?1 AS x,?1+0 UNION ALL SELECT ?2,9 ORDER BY x+0", 1},
      Case{"SELECT id AS x,id+1 FROM Items UNION ALL SELECT 9,10 ORDER BY x+1", 1},
      Case{"SELECT id+10 AS id,id+1 FROM Items UNION ALL SELECT 9,10 ORDER BY id+1", 1},
      Case{"SELECT Name AS x,lower(Name) FROM Items "
           "UNION ALL SELECT 'z','z' ORDER BY lower(x)",
           1},
      Case{"SELECT sum(id) AS x,sum(id)+1 FROM Items "
           "UNION ALL SELECT 0,1 ORDER BY x+1",
           1},
      Case{"SELECT 7,3 UNION ALL SELECT 2 AS x,2+1 ORDER BY x+1", 1},
      Case{"SELECT (SELECT 7) AS x,(SELECT 7)+0 "
           "UNION ALL SELECT 1 AS x,1+0 ORDER BY x+0",
           1},
      Case{"SELECT (SELECT 7) IN () AS x,((SELECT 7) IN ())+0 "
           "UNION ALL SELECT 2,9 ORDER BY x+0",
           1},
      Case{"SELECT a.* FROM Items a,Items b ORDER BY id", 0},
      Case{"SELECT a.* FROM Items a,Items b ORDER BY Name COLLATE NOCASE DESC", 1},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const BoundSelect bound = BindOrThrow(test.sql, catalog);
    ASSERT_EQ(1U, bound.order_by().size());
    EXPECT_EQ(std::optional{test.column}, bound.order_by()[0].result_column);
  }
  ExpectBindError("SELECT a.* FROM Items a,Items b ORDER BY id+0", catalog,
                  BindErrorCode::AmbiguousColumn, "ambiguous column name: id");
  for (const std::string_view sql : {
           "SELECT 7 AS x,7+0 UNION ALL SELECT 2,9 ORDER BY x+1",
           "SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY Items.x",
           "SELECT sum(id) AS x,sum(id)+1 FROM Items "
           "UNION ALL SELECT 0,1 ORDER BY sum(x)+1",
           "SELECT (SELECT 7) AS x,(SELECT 7)+0 "
           "UNION ALL SELECT 2,9 ORDER BY x+0",
           "SELECT EXISTS(SELECT o.id+1 AS x,o.id+2 "
           "UNION ALL SELECT 0,1 ORDER BY o.id+2) FROM Items o",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::CompoundOrderByTerm,
                    "1 ORDER BY term does not match any column in the result set");
  }
}

TEST(Binder, PreservesOriginalResultAliasScopesAcrossCompoundTrials) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  BoundSelect original = BindOrThrow(
      "SELECT EXISTS(SELECT (SELECT o.id) AS x,(SELECT o.id)+0 "
      "UNION ALL SELECT 1 AS x,1+0 ORDER BY x+0) AS v FROM Items o WHERE v",
      catalog);
  const BoundSelect moved = std::move(original);
  ASSERT_EQ(7U, moved.query_count());
  for (const BoundQueryId owner : {BoundQueryId{1}, BoundQueryId{4}}) {
    SCOPED_TRACE(owner.value());
    const BoundQuery& query = moved.query(owner);
    EXPECT_EQ(std::optional{BoundQueryId{0}}, query.parent);
    EXPECT_TRUE(query.order_by.empty());
    EXPECT_FALSE(query.captures.empty());
    ASSERT_EQ(2U, query.output_columns.size());
    EXPECT_EQ("x", query.output_columns[0].name);
    for (const std::uint32_t offset : {1U, 2U}) {
      const BoundQuery& child = moved.query(BoundQueryId{owner.value() + offset});
      EXPECT_EQ(std::optional{owner}, child.parent);
      EXPECT_FALSE(child.captures.empty());
    }
  }

  for (const std::string_view sql : {
           "SELECT 7 AS true WHERE EXISTS(SELECT true AS x,true+0 "
           "UNION ALL SELECT 0,1 ORDER BY x+0)",
           R"(SELECT 7 AS x WHERE EXISTS(SELECT "x" AS y,"x"+0 )"
           "UNION ALL SELECT 0,1 ORDER BY y+0)",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    ASSERT_EQ(2U, bound.query_count());
    const BoundQuery& query = bound.query(BoundQueryId{1});
    ASSERT_EQ(1U, query.captures.size());
    const auto* context = std::get_if<BoundQueryContextCapture>(&query.captures[0]);
    ASSERT_NE(nullptr, context);
    EXPECT_EQ(BoundQueryId{0}, context->query);
  }

  for (const std::string_view sql : {
           "SELECT EXISTS(SELECT sum(o.id) AS x,sum(o.id)+0 "
           "UNION ALL SELECT 0,1 ORDER BY x+0) FROM Items o",
           "SELECT EXISTS(SELECT o.id AS x,sum(o.id)+0 "
           "UNION ALL SELECT 0,1 ORDER BY sum(x)+0) FROM Items o",
           "SELECT sum(id) AS x FROM Items HAVING EXISTS(SELECT x AS y,x+0 "
           "UNION ALL SELECT 0,1 ORDER BY y+0)",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    const auto& core =
        std::get<BoundSelectCore>(bound.query_cores()[bound.query(BoundQueryId{0}).core_begin]);
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_EQ(1U, core.aggregate->invocations.size());
    const BoundAggregateInvocationId invocation = core.aggregate->invocations[0];
    ASSERT_LT(invocation.value(), bound.aggregate_invocations().size());
    EXPECT_EQ(BoundQueryId{0}, bound.aggregate_invocations()[invocation.value()].owner);
    ASSERT_EQ(2U, bound.query_count());
    EXPECT_TRUE(bound.query(BoundQueryId{1}).order_by.empty());
  }
}

TEST(Binder, ResolvesCompoundOrderTermsBeforePublishingKeys) {
  const auto bound = BindSelectStatement(
      ParseTree("SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3"), TestCatalog());
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(BindErrorCode::OrderByTermOutOfRange, bound.error().code);
  EXPECT_EQ("2 ORDER BY term out of range - should be between 1 and 1", bound.error().detail);
  EXPECT_FALSE(bound.error().requires_schema_check);

  struct Case {
    std::string_view sql;
    std::size_t term;
  };
  const auto catalog = TestCatalog();
  for (const Case& test : {
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY missing,3", 2},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY absent_function(),3", 2},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY 1 COLLATE missing_collation,3", 2},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY 3,missing", 1},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY 1,missing,3", 3},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY missing,0 COLLATE NOCASE", 2},
           Case{"VALUES(1),(2) UNION ALL SELECT 3 ORDER BY column1+1,3", 2},
           Case{"VALUES(1),(2 IS 2) UNION ALL SELECT 3 ORDER BY missing,3", 2},
           Case{"SELECT 1 UNION SELECT 2 ORDER BY 1 COLLATE missing_collation,3", 2},
           Case{"SELECT EXISTS(SELECT 1 UNION ALL SELECT 2 ORDER BY missing,3)", 2},
           Case{"SELECT EXISTS(SELECT 1 UNION ALL SELECT 2 "
                "ORDER BY 1 COLLATE missing_collation,3)",
                2},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY missing,+(+3)", 2},
       }) {
    SCOPED_TRACE(test.sql);
    ExpectBindError(
        test.sql, catalog, BindErrorCode::OrderByTermOutOfRange,
        std::to_string(test.term) + " ORDER BY term out of range - should be between 1 and 1");
  }
  for (const Case& test : {
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY 1 COLLATE missing_collation,missing", 2},
           Case{
               "SELECT 1 UNION ALL SELECT 2 ORDER BY 1 COLLATE missing_collation,absent_function()",
               2},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY missing,1 COLLATE missing_collation", 1},
           Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY missing,other_missing", 1},
       }) {
    SCOPED_TRACE(test.sql);
    ExpectBindError(
        test.sql, catalog, BindErrorCode::CompoundOrderByTerm,
        std::to_string(test.term) + " ORDER BY term does not match any column in the result set");
  }
  ExpectBindError("SELECT 1 UNION ALL SELECT 2 ORDER BY 1 COLLATE missing_collation", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing_collation");
}

TEST(Binder, PublishesInterleavedCompoundKeysInSqlOrder) {
  struct Case {
    std::string_view sql;
    std::vector<std::size_t> columns;
    std::size_t queries = 1;
  };
  const std::array cases{
      Case{"SELECT 1 AS x,9 UNION ALL SELECT 2,8 AS y ORDER BY y,x", {1, 0}},
      Case{"SELECT 7 AS x,3 AS y UNION ALL SELECT 2,9 ORDER BY y,x,y", {1, 0, 1}},
      Case{"SELECT 1,9 UNION ALL SELECT 2,8 AS y UNION ALL SELECT 3 AS x,7 ORDER BY x,y", {0, 1}},
      Case{"VALUES(7,3),(8 IS 8,4),(9,5) UNION ALL SELECT 2,9 AS y ORDER BY y,column1,y",
           {1, 0, 1}},
      Case{"SELECT 1,9 UNION ALL SELECT 2 AS compound_order_result_name_longer_than_small_storage,"
           "8 AS y ORDER BY compound_order_result_name_longer_than_small_storage,y",
           {0, 1}},
      Case{"SELECT (SELECT 7) AS x,7+0 UNION ALL SELECT 8 AS x,8+0 ORDER BY x+0,2", {1, 1}, 2},
      Case{"SELECT 1 AS x,9 UNION ALL SELECT 2,8 AS y "
           "ORDER BY y COLLATE NOCASE,x DESC NULLS FIRST",
           {1, 0}},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    std::string sql{test.sql};
    BoundSelect original = BindOrThrow(sql, catalog);
    sql.assign(sql.size(), 'x');
    const BoundSelect moved = std::move(original);
    EXPECT_EQ(test.sql, moved.source().bytes());
    EXPECT_EQ(test.queries, moved.query_count());
    ASSERT_EQ(test.columns.size(), moved.order_by().size());
    for (std::size_t index = 0; index < test.columns.size(); ++index) {
      EXPECT_EQ(std::optional{test.columns[index]}, moved.order_by()[index].result_column);
    }
  }

  BoundSelect original = BindOrThrow(
      "SELECT EXISTS(SELECT (SELECT o.id) AS x,(SELECT o.id)+0 "
      "UNION ALL SELECT 1 AS x,1+0 ORDER BY x+0,1) AS v FROM Items o WHERE v",
      catalog);
  const BoundSelect moved = std::move(original);
  ASSERT_EQ(7U, moved.query_count());
  for (const BoundQueryId owner : {BoundQueryId{1}, BoundQueryId{4}}) {
    const BoundQuery& query = moved.query(owner);
    EXPECT_EQ(std::optional{BoundQueryId{0}}, query.parent);
    EXPECT_TRUE(query.order_by.empty());
    EXPECT_FALSE(query.captures.empty());
    for (const std::uint32_t offset : {1U, 2U}) {
      const BoundQuery& child = moved.query(BoundQueryId{owner.value() + offset});
      EXPECT_EQ(std::optional{owner}, child.parent);
      EXPECT_FALSE(child.captures.empty());
    }
  }
}

TEST(Binder, PreparesSourcesBeforeNamesAndCompoundAdmission) {
  struct Case {
    std::string_view sql;
    std::string_view source;
    bool schema_check = true;
  };
  const std::array cases{
      Case{"SELECT missing_name,(SELECT 1 FROM absent_child)", "absent_child"},
      Case{"SELECT missing_name,(SELECT 1 FROM absent_child) COLLATE BINARY", "absent_child"},
      Case{"SELECT group_concat((SELECT 1 FROM absent_arg) "
           "ORDER BY (SELECT 1 FROM absent_order)) FILTER(WHERE (SELECT 1 FROM absent_filter))",
           "absent_order"},
      Case{"SELECT missing_name,group_concat(1) FILTER(WHERE (SELECT 1 FROM absent_filter))",
           "absent_filter"},
      Case{"SELECT wrong.*,(SELECT 1 FROM absent_nested) FROM Items", "absent_nested"},
      Case{"SELECT wrong1.*,wrong2.* FROM Items", "wrong2", false},
      Case{"SELECT 1 FROM Items UNION ALL SELECT 1,2 FROM absent_right", "absent_right"},
      Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY (SELECT 1 FROM absent_order)", "absent_order"},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    ExpectPreparationError(test.sql, catalog, BindErrorCode::NoSuchTable,
                           "no such table: " + std::string{test.source}, test.schema_check);
  }
}

TEST(Binder, RetainsNativePendingSourceDiagnosticsAndHardGuards) {
  struct Case {
    std::string_view sql;
    std::string_view detail;
    BindErrorCode code = BindErrorCode::NoSuchTable;
    bool schema_check = false;
  };
  const std::array cases{
      Case{"SELECT (SELECT 1 FROM absent_child),wrong.* FROM Items", "no such table: absent_child",
           BindErrorCode::NoSuchTable, true},
      Case{"SELECT wrong.*,(SELECT 1),(SELECT 1 FROM absent_late) FROM Items",
           "no such table: wrong"},
      Case{"SELECT wrong.*,(SELECT 1 FROM Items),(SELECT 1 FROM absent_late) FROM Items",
           "no such table: wrong"},
      Case{"SELECT wrong_left.* FROM Items UNION ALL SELECT wrong_right.* FROM Items",
           "no such table: wrong_right"},
      Case{"SELECT wrong.* FROM Items a,Items b RIGHT JOIN Items c USING(id)",
           "no such table: wrong"},
      Case{"SELECT 1 FROM Items a,Items b RIGHT JOIN Items c USING(id,absent)",
           "cannot join using column absent - column not present in both tables",
           BindErrorCode::JoinConditionScope},
      Case{"SELECT (SELECT 1 FROM absent_child) FROM Items a,Items b "
           "RIGHT JOIN Items c USING(id)",
           "no such table: absent_child", BindErrorCode::NoSuchTable, true},
      Case{"SELECT (SELECT 1),(SELECT 1 FROM absent_late) FROM Items a,Items b "
           "RIGHT JOIN Items c USING(id)",
           "ambiguous reference to id in USING()", BindErrorCode::JoinConditionScope},
      Case{"SELECT wrong.* FROM Items a,Items b RIGHT JOIN Items c USING(id) NATURAL JOIN Items d",
           "ambiguous reference to id in USING()", BindErrorCode::JoinConditionScope},
      Case{"SELECT (SELECT 1 FROM absent_child) FROM Items a JOIN Items b USING(absent)",
           "cannot join using column absent - column not present in both tables",
           BindErrorCode::JoinConditionScope},
      Case{"SELECT (SELECT 1 FROM absent_child) FROM Items a NATURAL JOIN Items b ON 1",
           "a NATURAL join may not have an ON or USING clause", BindErrorCode::JoinConditionScope},
      Case{"SELECT wrong.*", "no such table: wrong"},
      Case{"SELECT *", "no tables specified", BindErrorCode::NoTablesSpecified},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    ExpectPreparationError(test.sql, catalog, test.code, test.detail, test.schema_check);
  }
}

TEST(Binder, WalksSourceClausesAndConvertedCompoundTailsInNativeOrder) {
  struct Case {
    std::string_view sql;
    std::string_view source;
  };
  const std::array cases{
      Case{"SELECT 1 FROM absent_left UNION ALL SELECT 1 FROM absent_right", "absent_right"},
      Case{"SELECT 1 FROM absent_left UNION ALL SELECT 2 "
           "ORDER BY (SELECT 1 FROM absent_order)",
           "absent_order"},
      Case{"SELECT 1 FROM absent_left UNION ALL SELECT 2 LIMIT (SELECT 1 FROM absent_limit)",
           "absent_limit"},
      Case{"SELECT 1 FROM absent_left UNION SELECT 2 "
           "ORDER BY (SELECT 1 FROM absent_order) COLLATE BINARY",
           "absent_left"},
      Case{"SELECT 1 FROM absent_left UNION SELECT 2 UNION ALL SELECT 3 "
           "ORDER BY +(SELECT 1 FROM absent_order) COLLATE BINARY",
           "absent_left"},
      Case{"SELECT 1 FROM absent_left UNION SELECT 2 "
           "ORDER BY ((SELECT 1 FROM absent_order) COLLATE BINARY)+1",
           "absent_left"},
      Case{"SELECT 1 FROM absent_left UNION SELECT 2 "
           "ORDER BY abs((SELECT 1 FROM absent_order) COLLATE BINARY)",
           "absent_left"},
      Case{"SELECT 1 FROM absent_left UNION SELECT 2 "
           "ORDER BY 1 COLLATE BINARY LIMIT (SELECT 1 FROM absent_limit)",
           "absent_left"},
      Case{"SELECT 1 FROM absent_left UNION SELECT 2 "
           "GROUP BY (SELECT 1 FROM absent_group) ORDER BY 1 COLLATE BINARY",
           "absent_left"},
      Case{"SELECT 1 FROM Items a JOIN Items b ON (SELECT 1 FROM absent_on) "
           "WHERE (SELECT 1 FROM absent_where)",
           "absent_where"},
      Case{"SELECT 1 FROM Items a JOIN Items b ON (SELECT 1 FROM absent_on) "
           "GROUP BY (SELECT 1 FROM absent_group)",
           "absent_on"},
      Case{"SELECT count(*) FROM Items GROUP BY (SELECT 1 FROM absent_group) "
           "HAVING (SELECT 1 FROM absent_having)",
           "absent_group"},
      Case{"SELECT count(*) FROM Items HAVING (SELECT 1 FROM absent_having) "
           "ORDER BY (SELECT 1 FROM absent_order)",
           "absent_having"},
      Case{"VALUES((SELECT 1 FROM absent_left)),((SELECT 1 FROM absent_right))", "absent_right"},
      Case{"VALUES((SELECT 1 FROM absent_left)),(2) UNION ALL SELECT 3 "
           "ORDER BY (SELECT 1 FROM absent_order)",
           "absent_order"},
      Case{"SELECT (SELECT 1 FROM absent_child) FROM CustomCollation a "
           "JOIN CustomCollation b USING(Value)",
           "absent_child"},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    ExpectPreparationError(test.sql, catalog, BindErrorCode::NoSuchTable,
                           "no such table: " + std::string{test.source}, true);
  }
  ExpectPreparationError(
      "SELECT wrong.* FROM Items UNION SELECT 2 "
      "ORDER BY (SELECT 1 FROM absent_order) COLLATE BINARY",
      catalog, BindErrorCode::NoSuchTable, "no such table: wrong", false);
}

TEST(Binder, AppliesFinalExpansionWidthAfterPendingWildcardDiagnostics) {
  const auto catalog = TestCatalog();
  const BindOptions options{.maximum_result_columns = 5};
  for (const std::string_view sql : {
           "SELECT *,(SELECT 1 FROM absent_child) FROM Items",
           "SELECT wrong.*,Items.*,1 FROM Items",
       }) {
    ExpectPreparationError(sql, catalog, BindErrorCode::ResultColumnLimitExceeded,
                           "too many columns in result set", false, options);
  }
  ExpectPreparationError("SELECT wrong.*,1,2,3,4,5 FROM Items", catalog, BindErrorCode::NoSuchTable,
                         "no such table: wrong", false, options);
  const BindOptions functions{.maximum_function_arguments = 1};
  ExpectPreparationError(
      "SELECT a.id FROM Items a JOIN Items b USING(id) "
      "RIGHT JOIN Items c USING(id)",
      catalog, BindErrorCode::FunctionArgumentLimitExceeded,
      "too many arguments on function coalesce", false, functions);
  ExpectPreparationError(
      "SELECT wrong.* FROM Items a JOIN Items b USING(id) "
      "RIGHT JOIN Items c USING(id)",
      catalog, BindErrorCode::NoSuchTable, "no such table: wrong", false, functions);
}

TEST(StatementBinder, SeparatesSourceConstructionHeightFromCallerResolutionDepth) {
  const auto catalog = TestCatalog();
  for (const std::size_t terms : {995U, 998U}) {
    std::string sum = "1";
    for (std::size_t index = 1; index < terms; ++index) {
      sum += "+1";
    }
    const std::string query =
        "(SELECT (SELECT 1 FROM absent) FROM wr a JOIN wr b ON (" + sum + ") NATURAL JOIN wr c)";
    for (const std::string& sql :
         {"UPDATE Items SET id=" + query, "INSERT INTO Items(id) VALUES(" + query + ")"}) {
      SCOPED_TRACE(terms);
      SCOPED_TRACE(sql);
      const auto bound = BindStatement(ParseTree(sql), catalog);
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(BindErrorCode::NoSuchTable, bound.error().code);
      EXPECT_EQ("no such table: absent", bound.error().detail);
      EXPECT_TRUE(bound.error().requires_schema_check);
    }
  }
}

TEST(Binder, RetainsPendingFunctionConstructionHeightAtTheJoinBoundary) {
  const auto catalog = TestCatalog();
  for (const bool argument_limit : {false, true}) {
    for (const std::size_t names : {997U, 998U, 999U}) {
      std::string sql = "SELECT 1 FROM Items a JOIN Items b USING(id)";
      sql += argument_limit ? " RIGHT JOIN Items c USING(" : ",Items c RIGHT JOIN Items d USING(";
      for (std::size_t index = 0; index < names; ++index) {
        sql += index == 0U ? "id" : ",id";
      }
      sql += ')';
      const BindOptions options =
          argument_limit ? BindOptions{.maximum_function_arguments = 1} : BindOptions{};
      const bool exceeds_depth = names == 999U;
      const auto code = exceeds_depth
                            ? BindErrorCode::ExpressionDepthExceeded
                            : (argument_limit ? BindErrorCode::FunctionArgumentLimitExceeded
                                              : BindErrorCode::JoinConditionScope);
      const std::string_view detail =
          exceeds_depth ? "Expression tree is too large (maximum depth 1000)"
                        : (argument_limit ? "too many arguments on function coalesce"
                                          : "ambiguous reference to id in USING()");
      SCOPED_TRACE(names);
      SCOPED_TRACE(argument_limit);
      ExpectPreparationError(sql, catalog, code, detail, false, options);
    }
  }
}

TEST(Binder, PreparesDetachedProducerSourcesWithoutRevivingIncomingModifiers) {
  const auto catalog = TestCatalog();
  ExpectPreparationError("VALUES(abs(1 ORDER BY (SELECT 1 FROM absent_order))),(2)", catalog,
                         BindErrorCode::NoSuchTable, "no such table: absent_order", true);
  ExpectPreparationError(
      "VALUES(abs(1 ORDER BY (SELECT 1 FROM absent_first))),(2) "
      "UNION ALL SELECT 3 FROM absent_future "
      "ORDER BY (SELECT 1 FROM absent_tail)",
      catalog, BindErrorCode::NoSuchTable, "no such table: absent_first", true);
  for (const std::string_view sql : {
           "VALUES(1),(abs(1 ORDER BY (SELECT 1 FROM absent_order)))",
           "SELECT count(ORDER BY (SELECT 1 FROM absent_order))",
           "SELECT 0 AND (SELECT 1 FROM absent_deleted)",
       }) {
    SCOPED_TRACE(sql);
    const auto check = [](const BoundSelect& select) {
      EXPECT_EQ(1U, select.query_count());
      EXPECT_TRUE(select.source_columns().empty());
    };
    check(BindOrThrow(sql, catalog));
    const auto statement = BindStatementOrThrow(sql, catalog);
    check(std::get<BoundSelect>(statement));
  }
  ExpectPreparationError(
      "SELECT count(ORDER BY (SELECT 1 FROM absent_order)) "
      "FILTER(WHERE (SELECT 1 FROM absent_filter))",
      catalog, BindErrorCode::NoSuchTable, "no such table: absent_filter", true);
  ExpectPreparationError(
      "SELECT 0 AND (SELECT 1 FROM absent_deleted),"
      "(SELECT 1 FROM absent_live)",
      catalog, BindErrorCode::NoSuchTable, "no such table: absent_live", true);
  ExpectPreparationError(
      "SELECT 1 FROM Items a JOIN Items b "
      "ON (SELECT 1 FROM absent_on) WHERE 0",
      catalog, BindErrorCode::NoSuchTable, "no such table: absent_on", true);
}

TEST(Binder, KeepsPreparedMetadataSeparateFromRealCopiedSourceOwners) {
  constexpr std::string_view sql =
      "SELECT (SELECT preparation_source_alias_longer_than_small_storage.Name "
      "FROM Items AS preparation_source_alias_longer_than_small_storage) AS x "
      "FROM Items o WHERE x";
  const auto catalog = TestCatalog();
  const auto check = [&](const BoundSelect& select) {
    EXPECT_EQ(sql, select.source().bytes());
    ASSERT_EQ(3U, select.query_count());
    ASSERT_EQ(3U, select.query_cores().size());
    EXPECT_EQ(15U, select.source_columns().size());
    EXPECT_EQ("TEXT", select.result_columns().front().declared_type);
    for (std::uint32_t index = 0; index < 3U; ++index) {
      const auto& query = select.query(BoundQueryId{index});
      const auto& core = std::get<BoundSelectCore>(select.query_cores()[query.core_begin]);
      ASSERT_EQ(1U, core.table_sources.size());
      EXPECT_EQ(BoundSourceId{index}, core.table_sources.front().id);
      for (const auto& column :
           select.source_columns().subspan(core.source_column_begin, core.source_column_count)) {
        EXPECT_EQ(core.table_sources.front().id, column.source);
      }
      if (index != 0U) {
        EXPECT_EQ(std::optional{BoundQueryId{0}}, query.parent);
      }
    }
  };
  BoundSelect select = BindOrThrow(sql, catalog);
  BoundSelect moved = std::move(select);
  check(moved);
  BoundStatement statement = BindStatementOrThrow(sql, catalog);
  BoundStatement moved_statement = std::move(statement);
  check(std::get<BoundSelect>(moved_statement));
  for (const std::string_view exists_sql : {
           "SELECT EXISTS(SELECT 1 ORDER BY (SELECT id FROM Items))",
           "SELECT EXISTS(SELECT 1 ORDER BY (SELECT id FROM Items)) AS x FROM Items WHERE x",
       }) {
    const auto exists = BindOrThrow(exists_sql, catalog);
    for (std::uint32_t index = 1; index < exists.query_count(); ++index) {
      EXPECT_TRUE(exists.query(BoundQueryId{index}).order_by.empty());
    }
  }
}

TEST(Binder, ResolvesCompoundComparisonNamesWithoutDescendingIntoQueries) {
  struct Case {
    std::string_view sql;
    bool schema_check;
  };
  const std::array cases{
      Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY (SELECT missing_inner)", false},
      Case{"VALUES(7),(8) UNION ALL SELECT 9 ORDER BY (SELECT missing_inner)", false},
      Case{"VALUES(7),(8) UNION ALL SELECT 9 "
           "ORDER BY (SELECT \"2-ROW VALUES CLAUSE\".column1)",
           false},
      Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY (SELECT 1 WHERE missing_inner)", false},
      Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY EXISTS(SELECT missing_inner)", false},
      Case{"SELECT 1 UNION SELECT 2 ORDER BY (SELECT missing_inner) COLLATE BINARY", false},
      Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY (SELECT absent_function())+missing_sibling", true},
      Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY (SELECT 1,2)+missing_sibling", true},
      Case{"SELECT 1 UNION ALL SELECT 2 "
           "ORDER BY coalesce((SELECT absent_function()),missing_sibling)",
           true},
      Case{"SELECT 1 UNION ALL SELECT 2 "
           "ORDER BY abs(absent_function())+missing_sibling+(SELECT 1)",
           true},
      Case{"SELECT 1 UNION ALL SELECT 2 "
           "ORDER BY likelihood((SELECT missing_inner),missing_probability)+missing_sibling",
           true},
      Case{"SELECT 1 UNION ALL SELECT 2 "
           "ORDER BY sum((SELECT absent_function()) ORDER BY missing_modifier)",
           true},
      Case{"SELECT 1 UNION ALL SELECT 2 "
           "ORDER BY sum((SELECT absent_function())) FILTER(WHERE missing_modifier)",
           true},
      Case{"SELECT 1 UNION ALL SELECT 2 "
           "ORDER BY abs((SELECT missing_inner) ORDER BY missing_modifier)",
           false},
      Case{"SELECT 1 UNION ALL SELECT 2 ORDER BY (SELECT missing_inner) IN (1)", false},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    ExpectPreparationError(test.sql, catalog, BindErrorCode::CompoundOrderByTerm,
                           "1 ORDER BY term does not match any column in the result set",
                           test.schema_check);
  }
}

TEST(Binder, PreservesComparisonFunctionAbortBoundariesAndOrdinaryQueryBinding) {
  const auto catalog = TestCatalog();
  constexpr std::string_view compound =
      "SELECT sum(id) AS x FROM Items UNION ALL SELECT sum(id) AS x FROM Items ORDER BY ";
  struct Case {
    std::string_view term;
    bool schema_check;
  };
  for (const Case test : {
           Case{"group_concat(x,missing_late)", false},
           Case{"group_concat(x,missing_late)+missing_outer", true},
           Case{"group_concat(x,missing_late ORDER BY missing_order)", true},
           Case{"group_concat(x,missing_late) FILTER(WHERE missing_filter)", true},
       }) {
    ExpectPreparationError(
        std::string{compound} + std::string{test.term}, catalog, BindErrorCode::CompoundOrderByTerm,
        "1 ORDER BY term does not match any column in the result set", test.schema_check);
  }
  ExpectPreparationError("SELECT 1 ORDER BY (SELECT missing_inner)", catalog,
                         BindErrorCode::NoSuchColumn, "no such column: missing_inner", true);
  ExpectPreparationError("SELECT (SELECT missing_inner) AS x UNION ALL SELECT 2 ORDER BY x",
                         catalog, BindErrorCode::NoSuchColumn, "no such column: missing_inner",
                         true);
}

TEST(Binder, RestoresComparisonCompletionBeforeMatchingALaterCore) {
  const auto catalog = TestCatalog();
  constexpr std::string_view sql =
      "SELECT (SELECT id FROM Items) AS id UNION ALL SELECT id+0 FROM Items ORDER BY id+0";
  const auto check = [](const BoundSelect& bound) {
    EXPECT_EQ(2U, bound.query_count());
    EXPECT_EQ(3U, bound.query_cores().size());
    EXPECT_EQ(10U, bound.source_columns().size());
    ASSERT_EQ(1U, bound.order_by().size());
    EXPECT_EQ(std::optional<std::size_t>{0}, bound.order_by().front().result_column);
    EXPECT_EQ("id", bound.result_columns().front().name);
    EXPECT_EQ(std::optional{BoundQueryId{0}}, bound.query(BoundQueryId{1}).parent);
  };
  BoundSelect bound = BindOrThrow(sql, catalog);
  BoundSelect moved = std::move(bound);
  check(moved);
  BoundStatement statement = BindStatementOrThrow(sql, catalog);
  check(std::get<BoundSelect>(statement));
}

TEST(Binder, ResolvesLimitNamesBeforeQueryBodyAndWidth) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT absent_result() LIMIT missing_limit",
           "SELECT 1 WHERE absent_where() LIMIT missing_limit",
           "SELECT 1 ORDER BY absent_order() LIMIT missing_limit",
           "SELECT 1 UNION ALL SELECT 2,3 LIMIT missing_limit",
           "VALUES(absent_first()) UNION ALL SELECT 2 LIMIT missing_limit",
           "SELECT EXISTS(SELECT absent_result() LIMIT missing_limit)",
           "SELECT absent_result() LIMIT 1 OFFSET missing_limit",
           "SELECT absent_result() LIMIT missing_limit,1",
           "SELECT 7 LIMIT 0x10000000000000000 OFFSET missing_limit",
       }) {
    ExpectPreparationError(sql, catalog, BindErrorCode::NoSuchColumn,
                           "no such column: missing_limit", true);
  }
  ExpectPreparationError("SELECT missing_result LIMIT absent_limit()", catalog,
                         BindErrorCode::NoSuchFunction, "no such function: absent_limit", false);
}

TEST(Binder, PreservesOrdinaryLimitFunctionDiagnosticsAndWalkAborts) {
  struct Case {
    std::string_view term;
    BindErrorCode code;
    std::string_view detail;
    bool schema_check;
  };
  const auto catalog = TestCatalog();
  for (const Case test : {
           Case{"sum(0x10000000000000000+missing_limit)", BindErrorCode::AggregateMisuse,
                "misuse of aggregate function sum()", false},
           Case{"sum(0x10000000000000000)", BindErrorCode::AggregateMisuse,
                "misuse of aggregate function sum()", false},
           Case{"coalesce(sum(0x10000000000000000),missing_limit)", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"count(0x10000000000000000)+missing_limit", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function(1+missing_limit)", BindErrorCode::NoSuchFunction,
                "no such function: absent_function", false},
           Case{"absent_function(missing_limit)", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function()+missing_limit", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function()+(0+missing_limit)", BindErrorCode::NoSuchFunction,
                "no such function: absent_function", false},
           Case{"abs(1,2)+missing_limit", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"abs(1+missing_limit,2)", BindErrorCode::WrongFunctionArity,
                "wrong number of arguments to function abs()", false},
           Case{"likelihood(1,missing_probability)+missing_limit", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
       }) {
    ExpectPreparationError("SELECT missing_result LIMIT " + std::string{test.term}, catalog,
                           test.code, test.detail, test.schema_check);
  }
}

TEST(Binder, PreservesLimitCallbackAndOffsetBoundaries) {
  struct Case {
    std::string_view tail;
    BindErrorCode code;
    std::string_view detail;
    bool schema_check;
  };
  const auto catalog = TestCatalog();
  for (const Case test : {
           Case{"(absent_function() IS NULL)+missing_limit", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function()+(missing_limit IS NULL)", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function()+(1 IS missing_limit)", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function()+(missing_limit IS TRUE)", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function()+(SELECT missing_limit)", BindErrorCode::NoSuchColumn,
                "no such column: missing_limit", true},
           Case{"absent_function()+(SELECT 1,missing_limit)", BindErrorCode::NoSuchFunction,
                "no such function: absent_function", false},
           Case{"absent_function()+(SELECT 1 LIMIT missing_limit)", BindErrorCode::NoSuchFunction,
                "no such function: absent_function", false},
           Case{"absent_function() OFFSET missing_offset", BindErrorCode::NoSuchColumn,
                "no such column: missing_offset", true},
           Case{"absent_function() OFFSET (0+missing_offset)", BindErrorCode::NoSuchFunction,
                "no such function: absent_function", false},
           Case{"1 OFFSET sum(0x10000000000000000+missing_offset)", BindErrorCode::AggregateMisuse,
                "misuse of aggregate function sum()", false},
       }) {
    ExpectPreparationError("SELECT missing_result LIMIT " + std::string{test.tail}, catalog,
                           test.code, test.detail, test.schema_check);
  }
}

TEST(Binder, StopsInheritedLimitQueryErrorsAtTheNativeFirstResult) {
  const auto catalog = TestCatalog();
  for (const std::string_view query : {
           "SELECT missing_left UNION ALL SELECT 1",
           "SELECT 1,2 UNION ALL SELECT 3",
           "SELECT * FROM Items WHERE missing_where",
           "VALUES(missing_left),(1)",
       }) {
    ExpectPreparationError("SELECT 1 LIMIT absent_function()+(" + std::string{query} + ")", catalog,
                           BindErrorCode::NoSuchFunction, "no such function: absent_function",
                           false);
  }
  for (const std::string_view query : {
           "SELECT 1 UNION ALL SELECT missing_right",
           "VALUES(1),(missing_right)",
       }) {
    ExpectPreparationError("SELECT 1 LIMIT absent_function()+(" + std::string{query} + ")", catalog,
                           BindErrorCode::NoSuchColumn, "no such column: missing_right", true);
  }
}

TEST(Binder, AbortsNormalizedLimitConstantsBeforeOffsetNames) {
  const auto catalog = TestCatalog();
  for (const std::string_view constant : {
           "(0)",
           "((0))",
           "(1 IS NOT NULL)",
           "(missing_dead IN ())",
       }) {
    ExpectPreparationError(
        "SELECT 1 LIMIT absent_function()+" + std::string{constant} + " OFFSET missing_offset",
        catalog, BindErrorCode::NoSuchFunction, "no such function: absent_function", false);
  }
}

TEST(Binder, RetainsAggregateModifierNamesAfterFailedLimitArguments) {
  const auto catalog = TestCatalog();
  ExpectPreparationError(
      "SELECT missing_order LIMIT (SELECT sum(absent_function() ORDER BY missing_order))", catalog,
      BindErrorCode::NoSuchColumn, "no such column: missing_order", true);
  ExpectPreparationError(
      "SELECT missing_root LIMIT (SELECT sum(absent_function() ORDER BY 0+missing_order))", catalog,
      BindErrorCode::NoSuchFunction, "no such function: absent_function", false);
  ExpectPreparationError(
      "SELECT missing_filter LIMIT (SELECT sum(absent_function()) FILTER(WHERE missing_filter))",
      catalog, BindErrorCode::NoSuchColumn, "no such column: missing_filter", true);
}

TEST(Binder, PreservesLimitValueErrorsConstructionAndEmptyNameScope) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT missing_result LIMIT 0x10000000000000000",
           "SELECT missing_result LIMIT (SELECT 1,2)",
       }) {
    ExpectPreparationError(sql, catalog, BindErrorCode::NoSuchColumn,
                           "no such column: missing_result", true);
  }
  ExpectPreparationError("SELECT id FROM Items LIMIT (SELECT id)", catalog,
                         BindErrorCode::NoSuchColumn, "no such column: id", true);
  ExpectPreparationError("SELECT 1 FROM missing_source LIMIT missing_limit", catalog,
                         BindErrorCode::NoSuchTable, "no such table: missing_source", true);
  for (const std::string_view sql : {
           "SELECT 7 LIMIT 0x10000000000000000",
           "VALUES(0x10000000000000000),(2) UNION ALL SELECT 3 LIMIT missing_limit",
           "VALUES(1),(0x10000000000000000) UNION ALL SELECT 3 LIMIT missing_limit",
       }) {
    ExpectPreparationError(sql, catalog, BindErrorCode::InvalidLiteral,
                           "hex literal too big: 0x10000000000000000", false);
  }
  ExpectPreparationError("SELECT 7 LIMIT (SELECT 1,2)", catalog, BindErrorCode::ColumnCountMismatch,
                         "sub-select returns 2 columns - expected 1", false);
}

TEST(Binder, DefersDistinctAggregateShapeUntilLimitValues) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT missing_result LIMIT (SELECT group_concat(DISTINCT Name,',') FROM Items)",
           "SELECT missing_result LIMIT (SELECT count(DISTINCT))",
           "SELECT 1 LIMIT (SELECT group_concat(DISTINCT Name,',') FROM Items) "
           "OFFSET missing_result",
           "SELECT 1 LIMIT (SELECT group_concat(DISTINCT Name,',') FROM Items "
           "WHERE missing_result)",
       }) {
    ExpectPreparationError(sql, catalog, BindErrorCode::NoSuchColumn,
                           "no such column: missing_result", true);
  }
  ExpectPreparationError(
      "SELECT absent_result() LIMIT (SELECT group_concat(DISTINCT Name,',') FROM Items)", catalog,
      BindErrorCode::NoSuchFunction, "no such function: absent_result", false);
  ExpectPreparationError(
      "SELECT missing_result LIMIT (SELECT group_concat(DISTINCT missing_argument,',') FROM Items)",
      catalog, BindErrorCode::NoSuchColumn, "no such column: missing_argument", true);
}

TEST(Binder, RetainsRequiredDistinctShapeAsAValueError) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT 1 LIMIT (SELECT group_concat(DISTINCT Name,',') FROM Items)",
           "SELECT 1 LIMIT (SELECT count(DISTINCT))",
           "SELECT EXISTS(SELECT group_concat(DISTINCT Name,',') FROM Items)",
           "SELECT group_concat(DISTINCT Name,',') FROM Items WHERE 0",
       }) {
    SCOPED_TRACE(sql);
    const auto check = [](const auto& bound) {
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(BindErrorCode::WrongFunctionArity, bound.error().code);
      EXPECT_EQ("DISTINCT aggregates must have exactly one argument", bound.error().detail);
      EXPECT_TRUE(bound.error().value_requirement);
      EXPECT_FALSE(bound.error().requires_schema_check);
    };
    check(BindSelectStatement(ParseTree(sql), catalog));
    check(BindStatement(ParseTree(sql), catalog));
  }
}

TEST(Binder, RetainsDeferredDistinctArgumentsAcrossOwnerMoves) {
  constexpr std::string_view sql =
      "SELECT EXISTS(SELECT (SELECT group_concat(DISTINCT Name,',') FROM Items))";
  std::string input{sql};
  BoundSelect original = BindOrThrow(input, TestCatalog());
  input.assign(input.size(), 'x');
  const BoundSelect owner = std::move(original);
  EXPECT_EQ(sql, owner.source().bytes());
  ASSERT_EQ(1U, owner.aggregate_invocations().size());
  const BoundAggregateInvocation& invocation = owner.aggregate_invocations().front();
  EXPECT_TRUE(invocation.distinct);
  ASSERT_EQ(2U, invocation.arguments.size());
  const auto& core =
      std::get<BoundSelectCore>(owner.query_cores()[owner.query(invocation.owner).core_begin]);
  ASSERT_TRUE(core.aggregate.has_value());
  EXPECT_TRUE(std::ranges::contains(core.aggregate->invocations, BoundAggregateInvocationId{0}));
  const auto* separator =
      std::get_if<BoundLiteralTokenExpression>(&owner.expression(invocation.arguments[1]).payload);
  ASSERT_NE(nullptr, separator);
  EXPECT_EQ("','", separator->token.bytes());
}

TEST(StatementBinder, PreservesMutationNamesBeforeDistinctValueFailures) {
  const auto catalog = TestCatalog();
  const auto overwritten = BindStatement(
      ParseTree("UPDATE Items SET Name=(SELECT group_concat(DISTINCT Name,',') FROM Items),"
                "Name='kept'"),
      catalog);
  EXPECT_TRUE(overwritten.has_value()) << overwritten.error().detail;

  const auto missing = BindStatement(
      ParseTree("UPDATE Items SET Name=(SELECT group_concat(DISTINCT Name,',') FROM Items),"
                "Score=missing_value"),
      catalog);
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchColumn, missing.error().code);
  EXPECT_EQ("no such column: missing_value", missing.error().detail);
  EXPECT_TRUE(missing.error().requires_schema_check);
  EXPECT_FALSE(missing.error().value_requirement);

  const auto required = BindStatement(
      ParseTree(
          "UPDATE Items SET Name=(SELECT group_concat(DISTINCT Name,',') FROM Items) WHERE 0"),
      catalog);
  ASSERT_FALSE(required.has_value());
  EXPECT_EQ(BindErrorCode::WrongFunctionArity, required.error().code);
  EXPECT_TRUE(required.error().value_requirement);
}

TEST(Binder, RetainsLimitSourceMetadataAtItsNativeClausePosition) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT (VALUES(1 COLLATE missing_result),(2)) "
           "LIMIT (VALUES(1 COLLATE missing_limit),(2))",
           "SELECT 1 ORDER BY (VALUES(1 COLLATE missing_order),(2)) "
           "LIMIT (VALUES(1 COLLATE missing_limit),(2))",
       }) {
    ExpectPreparationError(sql, catalog, BindErrorCode::NoSuchCollation,
                           "no such collation sequence: missing_limit", false);
  }
  ExpectPreparationError(
      "SELECT (VALUES(1 COLLATE missing_left),(2)) "
      "UNION ALL SELECT (VALUES(1 COLLATE missing_right),(2)) "
      "LIMIT (VALUES(1 COLLATE missing_limit),(2))",
      catalog, BindErrorCode::NoSuchCollation, "no such collation sequence: missing_left", false);
}

TEST(Binder, RetainsRealLimitQueryOwnersAcrossMovesAndValueValidation) {
  const auto catalog = TestCatalog();
  constexpr std::string_view sql =
      "SELECT (SELECT id FROM Items) AS value FROM Items LIMIT (SELECT max(id) FROM Items)";
  const auto check = [](const BoundSelect& bound) {
    ASSERT_EQ(3U, bound.query_count());
    ASSERT_EQ(3U, bound.query_cores().size());
    ASSERT_EQ(1U, bound.result_columns().size());
    ASSERT_NE(nullptr, bound.limit());
    const auto* limit =
        std::get_if<BoundSubqueryExpression>(&bound.expression(bound.limit()->limit).payload);
    ASSERT_NE(nullptr, limit);
    const auto* result = std::get_if<BoundSubqueryExpression>(
        &bound.expression(bound.result_columns().front().expression).payload);
    ASSERT_NE(nullptr, result);
    EXPECT_NE(limit->query, result->query);
    EXPECT_EQ(std::optional{BoundQueryId{0}}, bound.query(limit->query).parent);
    EXPECT_EQ(std::optional{BoundQueryId{0}}, bound.query(result->query).parent);
    const auto source = [&](BoundQueryId query) {
      const auto& core =
          std::get<BoundSelectCore>(bound.query_cores()[bound.query(query).core_begin]);
      EXPECT_EQ(1U, core.table_sources.size());
      return core.table_sources.at(0).id;
    };
    EXPECT_NE(source(BoundQueryId{0}), source(limit->query));
    EXPECT_NE(source(BoundQueryId{0}), source(result->query));
    EXPECT_NE(source(limit->query), source(result->query));
  };
  BoundSelect bound = BindOrThrow(sql, catalog);
  BoundSelect moved = std::move(bound);
  check(moved);
  BoundStatement statement = BindStatementOrThrow(sql, catalog);
  check(std::get<BoundSelect>(statement));

  for (const std::size_t depth : {4U, 8U, 16U, 30U, 31U}) {
    std::string nested = "SELECT 1";
    for (std::size_t index = 0; index < depth; ++index) {
      nested = "SELECT 1 LIMIT (" + nested + ")";
    }
    const auto nested_bound = BindSelectStatement(ParseTree(nested), catalog);
    if (depth == 31U) {
      ASSERT_FALSE(nested_bound.has_value());
      EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, nested_bound.error().code);
      continue;
    }
    ASSERT_TRUE(nested_bound.has_value());
    ASSERT_EQ(depth + 1U, nested_bound->query_count());
    for (std::size_t index = 1; index < nested_bound->query_count(); ++index) {
      const BoundQueryId query{static_cast<std::uint32_t>(index)};
      ASSERT_TRUE(nested_bound->query(query).parent.has_value());
      EXPECT_LT(nested_bound->query(query).parent->value(), query.value());
    }
  }
}

TEST(Binder, InitializesSelectBeforeStaticCompoundAdmission) {
  struct Case {
    std::string_view sql;
    BindErrorCode code;
    std::string_view detail;
  };
  const std::array cases{
      Case{"SELECT ?0 UNION ALL SELECT 1,2", BindErrorCode::InvalidVariableNumber,
           "variable number must be between ?1 and ?2"},
      Case{"SELECT 1 UNION SELECT ?3,2", BindErrorCode::InvalidVariableNumber,
           "variable number must be between ?1 and ?2"},
      Case{"SELECT ?,? INTERSECT SELECT ?", BindErrorCode::ParameterLimitExceeded,
           "too many SQL variables"},
      Case{"SELECT (SELECT ?0) EXCEPT SELECT 1,2", BindErrorCode::InvalidVariableNumber,
           "variable number must be between ?1 and ?2"},
      Case{"SELECT coalesce(1,2,3) AND 1 UNION ALL SELECT 1,2",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"SELECT ?2 UNION ALL SELECT 1,2", BindErrorCode::CompoundColumnCount,
           "SELECTs to the left and right of UNION ALL "
           "do not have the same number of result columns"},
  };
  const auto catalog = TestCatalog();
  const BindOptions options{.maximum_parameters = 2, .maximum_function_arguments = 2};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto check = [&test](const auto& bound) {
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(test.code, bound.error().code);
      EXPECT_EQ(test.detail, bound.error().detail);
      EXPECT_FALSE(bound.error().requires_schema_check);
    };
    check(BindSelectStatement(ParseTree(test.sql), catalog, BindEnvironment::Core(), options));
    check(BindStatement(ParseTree(test.sql), catalog, BindEnvironment::Core(), options));
  }
  const auto check_valid = [](const BoundSelect& select) {
    EXPECT_EQ(2U, select.parameters().size());
    EXPECT_EQ(2U, select.query_cores().size());
    ASSERT_EQ(1U, select.result_columns().size());
    EXPECT_EQ("value", select.result_columns().front().name);
  };
  constexpr std::string_view valid = "SELECT ?2 AS value UNION ALL SELECT ?1";
  check_valid(BindOrThrow(valid, catalog, BindEnvironment::Core(), options));
  const auto statement = BindStatementOrThrow(valid, catalog, BindEnvironment::Core(), options);
  check_valid(std::get<BoundSelect>(statement));
}

TEST(Binder, PreservesZeroArgumentStarsDuringConstruction) {
  struct Case {
    std::string_view sql;
    std::optional<BindErrorCode> error{};
    std::string_view detail{};
  };
  const std::array cases{
      Case{"SELECT count(*)"},
      Case{"SELECT count() AND 1"},
      Case{"SELECT count(*) AND 1"},
      Case{"SELECT count(*) FILTER(WHERE 1)"},
      Case{"SELECT count(*) FILTER(WHERE 1) AND 1"},
      Case{"SELECT count(*) AND (VALUES(1),(2))"},
      Case{"SELECT count(*) AND 1 UNION ALL SELECT 1"},
      Case{"SELECT count(1) AND 1", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function count"},
      Case{"SELECT abs(*)", BindErrorCode::WrongFunctionArity,
           "wrong number of arguments to function abs()"},
      Case{"SELECT abs(*) AND 1", BindErrorCode::WrongFunctionArity,
           "wrong number of arguments to function abs()"},
  };
  const auto catalog = TestCatalog();
  const BindOptions options{.maximum_function_arguments = 0};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto check = [&test](const auto& bound) {
      if (!test.error.has_value()) {
        ASSERT_TRUE(bound.has_value()) << bound.error().detail;
        return;
      }
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(*test.error, bound.error().code);
      EXPECT_EQ(test.detail, bound.error().detail);
      EXPECT_FALSE(bound.error().requires_schema_check);
    };
    check(BindSelectStatement(ParseTree(test.sql), catalog, BindEnvironment::Core(), options));
    check(BindStatement(ParseTree(test.sql), catalog, BindEnvironment::Core(), options));
  }
}

TEST(Binder, OrdersOrdinaryConstructorsBeforeLaterParametersAndBinding) {
  struct Case {
    std::string_view sql;
    BindErrorCode code;
    std::string_view detail;
  };
  const std::array cases{
      Case{"SELECT coalesce(1,2,3) FROM absent_source",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"SELECT missing_name,coalesce(1,2,3)", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function coalesce"},
      Case{"SELECT coalesce(1,2,3) UNION ALL SELECT 1,2",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"SELECT 1 UNION ALL SELECT coalesce(1,2,3),2",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"SELECT coalesce(1,2,3),?0", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function coalesce"},
      Case{"SELECT ?0,coalesce(1,2,3)", BindErrorCode::InvalidVariableNumber,
           "variable number must be between ?1 and ?2"},
      Case{"SELECT coalesce(1,2,3) AND 1,?0", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function coalesce"},
      Case{"SELECT (SELECT coalesce(1,2,3)),?0", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function coalesce"},
      Case{"SELECT sum(1,2,3) FILTER(WHERE ?0)", BindErrorCode::InvalidVariableNumber,
           "variable number must be between ?1 and ?2"},
      Case{"SELECT sum(1,2,3 ORDER BY ?0)", BindErrorCode::InvalidVariableNumber,
           "variable number must be between ?1 and ?2"},
      Case{"SELECT sum(1,2,3) FILTER(WHERE coalesce(1,2,3))",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"SELECT sum(1,2,3 ORDER BY coalesce(1,2,3))",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"VALUES(coalesce(1,2,3)),(?0)", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function coalesce"},
      Case{"SELECT (VALUES(coalesce(1,2,3)),(2)),?0", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function coalesce"},
      Case{"SELECT coalesce(1,2,3),?,?,?", BindErrorCode::FunctionArgumentLimitExceeded,
           "too many arguments on function coalesce"},
      Case{"SELECT ?,?,?,coalesce(1,2,3)", BindErrorCode::ParameterLimitExceeded,
           "too many SQL variables"},
  };
  const auto catalog = TestCatalog();
  const BindOptions options{.maximum_parameters = 2, .maximum_function_arguments = 2};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto check = [&test](const auto& bound) {
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(test.code, bound.error().code);
      EXPECT_EQ(test.detail, bound.error().detail);
      EXPECT_FALSE(bound.error().requires_schema_check);
    };
    check(BindSelectStatement(ParseTree(test.sql), catalog, BindEnvironment::Core(), options));
    check(BindStatement(ParseTree(test.sql), catalog, BindEnvironment::Core(), options));
  }
}

TEST(Binder, OrdersPublicSyntaxConstructionBySourceRatherThanArenaPosition) {
  const auto catalog = TestCatalog();
  const BindOptions options{.maximum_parameters = 2, .maximum_function_arguments = 2};
  for (const bool statement_facade : {false, true}) {
    SCOPED_TRACE(statement_facade);
    auto parsed = ParseTree("SELECT coalesce(1,2,3),?0");
    ASSERT_EQ(5U, parsed.expressions().size());
    std::vector<Expression> expressions(parsed.expressions().begin(), parsed.expressions().end());
    std::rotate(expressions.begin(), expressions.end() - 1, expressions.end());
    auto& function = std::get<FunctionCallExpression>(expressions.back().payload);
    for (ExpressionId& argument : function.arguments) {
      ++argument.value;
    }
    Statement statement = parsed.statement();
    auto& core = std::get<SelectCore>(std::get<SelectStatement>(statement).first);
    core.result_columns[0].expression = ExpressionId{4};
    core.result_columns[1].expression = ExpressionId{0};
    auto tree = SyntaxTree::Create(std::string{parsed.source().bytes()}, std::move(expressions),
                                   std::move(statement));
    ASSERT_TRUE(tree.has_value()) << tree.error().ToString();
    const auto check = [](const auto& bound) {
      ASSERT_FALSE(bound.has_value());
      EXPECT_EQ(BindErrorCode::FunctionArgumentLimitExceeded, bound.error().code);
      EXPECT_EQ("too many arguments on function coalesce", bound.error().detail);
      EXPECT_FALSE(bound.error().requires_schema_check);
    };
    if (statement_facade) {
      check(BindStatement(std::move(*tree), catalog, BindEnvironment::Core(), options));
    } else {
      check(BindSelectStatement(std::move(*tree), catalog, BindEnvironment::Core(), options));
    }
  }
}

TEST(Binder, RetainsLexicalParameterMetadataThroughConstructionEvents) {
  struct Case {
    std::string_view sql;
    std::size_t parameter_count;
    std::uint32_t second_result_parameter;
  };
  const std::array cases{
      Case{"SELECT coalesce(:x,?5),?,?1,@x,$x,:x", 8U, 5U},
      Case{"SELECT group_concat(:x ORDER BY ?5) FILTER(WHERE ?),?1,@x,$x,:x", 8U, 0U},
      Case{"SELECT coalesce(:x,?5),?,?1,@x,$x,:x,0 AND ?9", 9U, 5U},
  };
  const auto catalog = TestCatalog();
  const BindOptions options{.maximum_parameters = 9, .maximum_function_arguments = 2};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto check = [&test](const BoundSelect& select) {
      ASSERT_EQ(test.parameter_count, select.parameters().size());
      EXPECT_EQ(":x", select.parameters()[0].name);
      for (std::size_t slot = 1; slot < 4U; ++slot) {
        EXPECT_FALSE(select.parameters()[slot].name.has_value());
      }
      EXPECT_EQ("?5", select.parameters()[4].name);
      EXPECT_FALSE(select.parameters()[5].name.has_value());
      EXPECT_EQ("@x", select.parameters()[6].name);
      EXPECT_EQ("$x", select.parameters()[7].name);
      if (test.parameter_count == 9U) {
        EXPECT_EQ("?9", select.parameters()[8].name);
      }
      const auto& parameter =
          std::get<BoundParameterExpression>(ResultExpression(select, 1).payload);
      EXPECT_EQ(BoundParameterId{test.second_result_parameter}, parameter.parameter);
    };
    BoundSelect select = BindOrThrow(test.sql, catalog, BindEnvironment::Core(), options);
    const BoundSelect moved = std::move(select);
    check(moved);
    BoundStatement statement =
        BindStatementOrThrow(test.sql, catalog, BindEnvironment::Core(), options);
    const BoundStatement moved_statement = std::move(statement);
    check(std::get<BoundSelect>(moved_statement));
  }
}

TEST(StatementBinder, ConstructsFunctionsBeforeMutationBindingAndLaterParameters) {
  struct Case {
    std::string_view sql;
    BindErrorCode code;
    std::string_view detail;
  };
  const std::array cases{
      Case{"UPDATE absent_target SET Value=coalesce(1,2,3)",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"UPDATE Items SET Value=coalesce(1,2,3),Value=?0",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"INSERT INTO Items(id,Value) VALUES(coalesce(1,2,3),?0)",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"DELETE FROM absent_target WHERE coalesce(1,2,3)",
           BindErrorCode::FunctionArgumentLimitExceeded, "too many arguments on function coalesce"},
      Case{"UPDATE Items SET Value=?0,Value=coalesce(1,2,3)", BindErrorCode::InvalidVariableNumber,
           "variable number must be between ?1 and ?2"},
  };
  const auto catalog = MutationCatalog();
  const BindOptions options{.maximum_parameters = 2, .maximum_function_arguments = 2};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound =
        BindStatement(ParseTree(test.sql), catalog, BindEnvironment::Core(), options);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(test.code, bound.error().code);
    EXPECT_EQ(test.detail, bound.error().detail);
    EXPECT_FALSE(bound.error().requires_schema_check);
  }
}

TEST(Binder, RejectsCompoundWidthsAndResolvesCompoundOrderTerms) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  ExpectBindError("VALUES(1),(2,3)", catalog, BindErrorCode::ValuesColumnCount,
                  "all VALUES must have the same number of terms");
  ExpectBindError("SELECT 1 UNION ALL SELECT 2,3", catalog, BindErrorCode::CompoundColumnCount,
                  "SELECTs to the left and right of UNION ALL "
                  "do not have the same number of result columns");

  const BoundSelect right_alias =
      BindOrThrow("SELECT 1 UNION SELECT 2 AS right_name ORDER BY right_name", catalog);
  EXPECT_EQ(std::optional<std::size_t>{0}, right_alias.order_by()[0].result_column);

  const BoundSelect right_expression =
      BindOrThrow("SELECT 1 UNION SELECT abs(2) ORDER BY abs(2)", catalog);
  EXPECT_EQ(std::optional<std::size_t>{0}, right_expression.order_by()[0].result_column);

  ExpectBindError("SELECT 1 UNION SELECT abs(2) ORDER BY abs(3)", catalog,
                  BindErrorCode::CompoundOrderByTerm,
                  "1 ORDER BY term does not match any column in the result set");
  ExpectBindError("SELECT 'a' UNION SELECT 1 ORDER BY 'z'", catalog,
                  BindErrorCode::CompoundOrderByTerm,
                  "1 ORDER BY term does not match any column in the result set");

  const BoundSelect arm_precedence =
      BindOrThrow(R"(SELECT "x",10 UNION SELECT 20 AS y,30 AS x ORDER BY "x")", catalog);
  EXPECT_EQ(std::optional<std::size_t>{0}, arm_precedence.order_by()[0].result_column);

  const BoundSelect wildcard =
      BindOrThrow("SELECT * FROM Items UNION SELECT * FROM Items ORDER BY Items.Name", catalog);
  EXPECT_EQ(std::optional<std::size_t>{1}, wildcard.order_by()[0].result_column);

  const BoundSelect output_collation = BindOrThrow(
      "SELECT 'a' COLLATE binary AS l "
      "UNION ALL SELECT 'B' COLLATE nocase AS r ORDER BY r",
      catalog);
  EXPECT_EQ("binary",
            output_collation.collations()[output_collation.order_by()[0].collation.value()].name);

  ExpectBindError("VALUES(no_such_function()),(1,2)", catalog, BindErrorCode::NoSuchFunction,
                  "no such function: no_such_function");
  ExpectBindError("SELECT no_such_function() UNION SELECT 2,3 UNION SELECT 4", catalog,
                  BindErrorCode::CompoundColumnCount,
                  "SELECTs to the left and right of UNION "
                  "do not have the same number of result columns");
}

TEST(Binder, PreservesConditionalParityAndScalarOverrideRules) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect conditionals = BindOrThrow(
      "SELECT iif(1,2), iif(1,2,3), iif(0,1,1,2), iif(0,1,0,2,3), "
      "abs(DISTINCT 1)",
      catalog);
  for (std::size_t index = 0; index < 4U; ++index) {
    const auto& conditional =
        std::get<BoundConditionalExpression>(ResultExpression(conditionals, index).payload);
    EXPECT_EQ(index + 2U, conditional.arguments.size());
  }
  EXPECT_TRUE(
      std::holds_alternative<BoundScalarCallExpression>(ResultExpression(conditionals, 4).payload));

  constexpr std::array<ScalarFunction, 2> kOverloads{
      ScalarFunction{"choose", FunctionArity::AtLeast(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, StubScalar},
      ScalarFunction{"choose", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, StubScalar},
  };
  const FunctionRegistry overload_registry{kOverloads};
  const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  const BoundSelect exact =
      BindOrThrow("SELECT choose(1,2)", catalog, BindEnvironment{overload_registry, collations, 7});
  const auto& exact_call = std::get<BoundScalarCallExpression>(ResultExpression(exact, 0).payload);
  EXPECT_TRUE(exact.functions()[exact_call.function.value()].deterministic);

  constexpr std::array<ScalarFunction, 1> kNonmatchingOverride{
      ScalarFunction{"coalesce", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, StubScalar},
  };
  const FunctionRegistry nonmatching_registry{kNonmatchingOverride};
  const BoundSelect lazy = BindOrThrow("SELECT coalesce(1,2)", catalog,
                                       BindEnvironment{nonmatching_registry, collations, 8});
  EXPECT_TRUE(std::holds_alternative<BoundCoalesceExpression>(ResultExpression(lazy, 0).payload));
}

TEST(Binder, OwnsPublishedStateAndRejectsInvalidEnvironments) {
  ASSERT_EQ(3U, kStaticInitializationEnvironment.collations().size());
  for (const Collation* collation : kStaticInitializationEnvironment.collations()) {
    EXPECT_NE(nullptr, collation);
  }

  CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect owned = [&catalog] {
    constexpr std::array<ScalarFunction, 1> kFunctions{
        ScalarFunction{"ephemeral", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, StubScalar},
    };
    const FunctionRegistry registry{kFunctions};
    const std::array<const Collation*, 3> collations{
        &BinaryCollation(),
        &NoCaseCollation(),
        &RTrimCollation(),
    };
    return BindOrThrow("SELECT ephemeral(Name) FROM Items", catalog,
                       BindEnvironment{registry, collations, 99});
  }();
  catalog.reset();
  EXPECT_EQ(99U, owned.registration_generation());
  EXPECT_NE(nullptr, owned.catalog());
  EXPECT_EQ("Name", owned.source_columns()[1].name);
  EXPECT_EQ("ephemeral", owned.functions().front().name);

  const CatalogSnapshotPtr validation_catalog = TestCatalog();
  const FunctionRegistry empty_registry{std::span<const ScalarFunction>{}};
  const std::array<const Collation*, 2> missing_binary{
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  BindSelectResult missing =
      BindSelectStatement(ParseTree("SELECT 1"), validation_catalog,
                          BindEnvironment{empty_registry, missing_binary, 0});
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, missing.error().code);

  const std::array<const Collation*, 2> null_descriptor{
      &BinaryCollation(),
      nullptr,
  };
  BindSelectResult invalid =
      BindSelectStatement(ParseTree("SELECT 1"), validation_catalog,
                          BindEnvironment{empty_registry, null_descriptor, 0});
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, invalid.error().code);

  BindSelectResult null_catalog = BindSelectStatement(ParseTree("SELECT 1"), CatalogSnapshotPtr{});
  ASSERT_FALSE(null_catalog.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, null_catalog.error().code);

  BindSelectResult non_select =
      BindSelectStatement(ParseTree("CREATE TABLE x(a)"), validation_catalog);
  ASSERT_FALSE(non_select.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, non_select.error().code);
}

TEST(Binder, RejectsLiteralTokensThatDoNotMatchTheirPublicAstKinds) {
  struct Case {
    std::string_view token;
    LiteralKind kind;
  };
  constexpr std::array cases{
      Case{.token = "x", .kind = LiteralKind::Integer},
      Case{.token = "1", .kind = LiteralKind::Real},
      Case{.token = "1.0", .kind = LiteralKind::Integer},
      Case{.token = "1__2", .kind = LiteralKind::Integer},
      Case{.token = "1_.0", .kind = LiteralKind::Real},
  };
  const CatalogSnapshotPtr catalog = TestCatalog();

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.token);
    std::string source{"SELECT "};
    source.append(test_case.token);
    const SourceSpan statement_span = Span(0, source.size());
    const SourceSpan token_span = Span(7, source.size());
    std::vector<Expression> expressions{
        Expression{
            .span = token_span,
            .payload =
                LiteralExpression{
                    .kind = test_case.kind,
                    .token = token_span,
                },
        },
    };
    Statement statement = SelectStatement{
        .span = statement_span,
        .first =
            SelectCore{
                .span = statement_span,
                .result_columns =
                    {
                        ResultColumn{
                            .span = token_span,
                            .expression = ExpressionId{0},
                        },
                    },
            },
    };
    Result<SyntaxTree> tree =
        SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement));
    ASSERT_TRUE(tree.has_value()) << tree.error().ToString();

    BindSelectResult bound = BindSelectStatement(std::move(*tree), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(BindErrorCode::InternalInvariant, bound.error().code);
    EXPECT_EQ("literal token does not match its AST kind: " + std::string{test_case.token},
              bound.error().detail);
  }

  std::string source{"SELECT likelihood(1,x)"};
  const SourceSpan statement_span = Span(0, source.size());
  const SourceSpan call_span = Span(7, source.size());
  const SourceSpan name_span = Span(7, 17);
  const SourceSpan value_span = Span(18, 19);
  const SourceSpan probability_span = Span(20, 21);
  std::vector<Expression> expressions{
      Expression{
          .span = value_span,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = value_span,
              },
      },
      Expression{
          .span = probability_span,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Real,
                  .token = probability_span,
              },
      },
      Expression{
          .span = call_span,
          .payload =
              FunctionCallExpression{
                  .name =
                      QualifiedName{
                          .span = name_span,
                          .parts = {name_span},
                      },
                  .arguments = {ExpressionId{0}, ExpressionId{1}},
              },
      },
  };
  Statement statement = SelectStatement{
      .span = statement_span,
      .first =
          SelectCore{
              .span = statement_span,
              .result_columns =
                  {
                      ResultColumn{
                          .span = call_span,
                          .expression = ExpressionId{2},
                      },
                  },
          },
  };
  Result<SyntaxTree> tree =
      SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement));
  ASSERT_TRUE(tree.has_value()) << tree.error().ToString();

  BindSelectResult bound = BindSelectStatement(std::move(*tree), catalog);
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(BindErrorCode::InternalInvariant, bound.error().code);
  EXPECT_EQ("literal token does not match its AST kind: x", bound.error().detail);
}

TEST(Binder, RejectsUnsupportedScopesAndConfiguredLimits) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  ExpectBindError("SELECT *", catalog, BindErrorCode::NoTablesSpecified, "no tables specified");
  ExpectBindError("SELECT Name REGEXP 'a%' FROM Items", catalog, BindErrorCode::UnsupportedFeature,
                  "pattern operators are not supported");
  ExpectBindError("SELECT Name FROM Items LIMIT Name", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: Name");
  ExpectBindError("SELECT 1 AS x, x", catalog, BindErrorCode::NoSuchColumn, "no such column: x");
  ExpectBindError("SELECT 1 AS x LIMIT x", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: x");
  ExpectBindError("SELECT * FROM Items", catalog, BindErrorCode::ResultColumnLimitExceeded,
                  "too many columns in result set", BindEnvironment::Core(),
                  BindOptions{.maximum_result_columns = 4});
  ExpectBindError("VALUES(1,2)", catalog, BindErrorCode::ResultColumnLimitExceeded,
                  "too many columns in result set", BindEnvironment::Core(),
                  BindOptions{.maximum_result_columns = 1});
  ExpectBindError("SELECT coalesce(1,2,3)", catalog, BindErrorCode::FunctionArgumentLimitExceeded,
                  "too many arguments on function coalesce", BindEnvironment::Core(),
                  BindOptions{.maximum_function_arguments = 2});
  ExpectBindError("SELECT count()", catalog, BindErrorCode::AggregateTermLimitExceeded,
                  "too many aggregate terms", BindEnvironment::Core(),
                  BindOptions{.maximum_aggregate_terms = 0});
  static_cast<void>(BindOrThrow("SELECT count() UNION ALL SELECT count()", catalog,
                                BindEnvironment::Core(),
                                BindOptions{.maximum_aggregate_terms = 1}));

  BindSelectResult unrepresentable = BindSelectStatement(
      ParseTree("SELECT 1"), catalog, BindEnvironment::Core(),
      BindOptions{
          .maximum_aggregate_terms =
              static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) + 1U,
      });
  ASSERT_FALSE(unrepresentable.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, unrepresentable.error().code);
  ExpectBindError("SELECT missing FROM Items", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: missing");
  ExpectBindError("SELECT 1 FROM Missing", catalog, BindErrorCode::NoSuchTable,
                  "no such table: Missing");
  ExpectBindError("SELECT -0x10000000000000000", catalog, BindErrorCode::InvalidLiteral,
                  "hex literal too big: -0x10000000000000000");
}

TEST(Binder, FastPathLeafAndBinaryBindingPreservesCurrentTimePatternAndRewriteSemantics) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  // Exercises unquoted 1-part/2-part identifier fast paths, boolean keywords,
  // 2-leaf BinaryExpression fast path (including LIKE pattern function flag and CURRENT_TIMESTAMP),
  // and CTE flattening non-determinism rejection on CURRENT_TIMESTAMP.
  const BoundSelect direct = BindOrThrow(
      "SELECT Items.id, true, false, Name LIKE 'a%', CURRENT_TIMESTAMP = 'x' "
      "FROM Items WHERE Items.id = 1 AND Score > 0",
      catalog);
  ASSERT_TRUE(direct.valid());
  const BoundQueryView view{direct};
  ASSERT_TRUE(view.valid());
  EXPECT_EQ(5U, view.result_columns().size());
  const BoundExpression& like_expr = view.expression(view.result_columns()[3].expression);
  EXPECT_TRUE(like_expr.properties.has_function_flag);
  const auto* like_call = std::get_if<BoundScalarCallExpression>(&like_expr.payload);
  ASSERT_NE(nullptr, like_call);
  ASSERT_EQ(2U, like_call->arguments.size());
  EXPECT_FALSE(view.expression(like_call->arguments[0]).properties.has_function_flag);
  EXPECT_FALSE(view.expression(like_call->arguments[1]).properties.has_function_flag);

  const BoundExpression& time_cmp = view.expression(view.result_columns()[4].expression);
  EXPECT_TRUE(time_cmp.properties.has_function_flag);
  const auto* cmp_payload = std::get_if<BoundComparisonExpression>(&time_cmp.payload);
  ASSERT_NE(nullptr, cmp_payload);
  EXPECT_TRUE(view.expression(cmp_payload->left).properties.has_function_flag);
  EXPECT_FALSE(view.expression(cmp_payload->right).properties.has_function_flag);

  // Out-of-range BoundQueryView is cleanly invalid.
  const BoundQueryView invalid_view{direct, BoundQueryId{99U}};
  EXPECT_FALSE(invalid_view.valid());

  // Non-deterministic CURRENT_TIMESTAMP in a CTE projection must NOT be flattened into outer query.
  BoundSelect nondet = BindOrThrow(
      "WITH t AS (SELECT id, CURRENT_TIMESTAMP AS ts FROM Items) SELECT id, ts FROM t", catalog);
  ASSERT_TRUE(nondet.RewriteSubqueries().has_value());
  ASSERT_GE(nondet.query_count(), 2U);
  EXPECT_FALSE(nondet.query(BoundQueryId{1U}).elided);

  // Deterministic CTE projection is cleanly flattened and elided.
  BoundSelect det = BindOrThrow(
      "WITH t AS (SELECT id, Score FROM Items WHERE id = 1) "
      "SELECT id, sum(Score), count(*) FROM t GROUP BY id HAVING count(*) > 0",
      catalog);
  ASSERT_TRUE(det.RewriteSubqueries().has_value());
  ASSERT_GE(det.query_count(), 2U);
  EXPECT_TRUE(det.query(BoundQueryId{1U}).elided);
}

TEST(Binder, ResultColumnStringViewLifetimesAndMaxScalarArgCount) {
  const auto catalog = TestCatalog();
  static_assert(std::is_trivially_copyable_v<BoundResultColumn>);
  static_assert(std::is_trivially_destructible_v<BoundResultColumn>);

  // Unquoted alias, quoted alias with escaped quote, base column, and scalar expression.
  BoundSelect aliased = BindOrThrow(
      "SELECT t.id AS plain_id, t.Name AS \"quoted\"\"name\", t.Score, "
      "coalesce(t.id, t.Score, 1, 2, 3), iif(t.id > 0, t.Name, 'x') "
      "FROM Items AS t",
      catalog);
  // Move BoundSelect to prove BoundResultColumn string_views remain valid across moves.
  const BoundSelect moved_aliased = std::move(aliased);
  ASSERT_EQ(5U, moved_aliased.result_columns().size());
  EXPECT_EQ("plain_id", moved_aliased.result_columns()[0].name);
  EXPECT_EQ("INTEGER", moved_aliased.result_columns()[0].declared_type);
  EXPECT_EQ("Items", moved_aliased.result_columns()[0].table_name);
  EXPECT_EQ("id", moved_aliased.result_columns()[0].origin_name);
  EXPECT_EQ("quoted\"name", moved_aliased.result_columns()[1].name);
  EXPECT_EQ("TEXT", moved_aliased.result_columns()[1].declared_type);
  EXPECT_EQ("Score", moved_aliased.result_columns()[2].name);
  EXPECT_EQ(5U, moved_aliased.max_scalar_arg_count());

  // 20-column VALUES spans both static column1..column16 and interned column17..column20 names.
  const BoundSelect wide_values =
      BindOrThrow("VALUES (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20)", catalog);
  ASSERT_EQ(20U, wide_values.result_columns().size());
  EXPECT_EQ("column1", wide_values.result_columns()[0].name);
  EXPECT_EQ("column16", wide_values.result_columns()[15].name);
  EXPECT_EQ("column17", wide_values.result_columns()[16].name);
  EXPECT_EQ("column20", wide_values.result_columns()[19].name);
  EXPECT_EQ(0U, wide_values.max_scalar_arg_count());
}

TEST(Binder, HotSpansStayConsistentAcrossMovesSubqueryRewriteAndPoolRelease) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  BoundSelect original = BindOrThrow(
      "WITH sub AS (SELECT id, Score FROM Items WHERE id > 0) "
      "SELECT id, SUM(Score), COUNT(*) FROM sub GROUP BY id HAVING COUNT(*) > 0",
      catalog);
  ASSERT_NE(nullptr, original.hot_spans_ptr());
  EXPECT_TRUE(original.has_all_core_collations());

  // Move construction transfers hot_spans_ptr cleanly and clears the moved-from source.
  BoundSelect moved = std::move(original);
  EXPECT_EQ(nullptr, original.hot_spans_ptr());
  ASSERT_NE(nullptr, moved.hot_spans_ptr());
  EXPECT_EQ(catalog.get(), moved.catalog());

  // RewriteSubqueries mutates expressions/query_cores and must refresh hot_spans_.
  const auto rewritten = moved.RewriteSubqueries();
  ASSERT_TRUE(rewritten.has_value());
  const BoundQueryView view{moved};
  EXPECT_EQ(moved.catalog(), view.catalog());
  EXPECT_EQ(moved.expressions().size(), view.expressions().size());
  EXPECT_EQ(moved.source_columns().size(), view.source_columns().size());
  EXPECT_EQ(moved.query_cores().size(), moved.hot_spans_ptr()->query_cores.size());
  EXPECT_EQ(moved.aggregate_functions().size(), view.aggregate_functions().size());
  EXPECT_EQ(moved.aggregate_invocations().size(), view.aggregate_invocations().size());

  // Move assignment preserves the refreshed hot_spans_ptr.
  BoundSelect assigned = BindOrThrow("SELECT 1", catalog);
  assigned = std::move(moved);
  EXPECT_EQ(nullptr, moved.hot_spans_ptr());
  ASSERT_NE(nullptr, assigned.hot_spans_ptr());
  EXPECT_EQ(catalog.get(), assigned.catalog());

  // Releasing storage for reuse resets hot_spans_ptr cleanly.
  SyntaxTree::RecycledStorage syn_pool;
  BoundSelect::RecycledStorage bind_pool = std::move(assigned).ReleaseStorageForReuse(&syn_pool);
  EXPECT_EQ(nullptr, assigned.hot_spans_ptr());
  EXPECT_FALSE(bind_pool.empty());
}

TEST(Binder, CompactOptionalWrappersPreserveBoundarySemantics) {
  const OptionalStringView empty_opt;
  EXPECT_FALSE(empty_opt.has_value());
  EXPECT_EQ(std::nullopt, empty_opt);
  EXPECT_NE("", empty_opt);
  EXPECT_EQ("fallback", empty_opt.value_or("fallback"));

  const OptionalStringView empty_str{""};
  EXPECT_TRUE(empty_str.has_value());
  EXPECT_NE(std::nullopt, empty_str);
  EXPECT_EQ("", empty_str);
  EXPECT_TRUE((*empty_str).empty());

  const std::string_view null_empty{nullptr, 0U};
  const OptionalStringView from_null_empty{null_empty};
  EXPECT_TRUE(from_null_empty.has_value());
  EXPECT_EQ("", from_null_empty);
  EXPECT_EQ(empty_str, from_null_empty);

  const std::array<char, 16> fixed_buf{'T', 'E', 'X', 'T', '\0'};
  const OptionalStringView from_buf{fixed_buf.data()};
  EXPECT_TRUE(from_buf.has_value());
  EXPECT_EQ(4U, (*from_buf).size());
  EXPECT_EQ("TEXT", from_buf);

  OptionalStringView text{"INTEGER"};
  EXPECT_TRUE(text.has_value());
  EXPECT_EQ("INTEGER", text);
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, text);
  const std::optional<std::string_view> std_opt = text;
  ASSERT_TRUE(std_opt.has_value());
  EXPECT_EQ("INTEGER", *std_opt);

  // Mixed OptionalStringView vs std::optional<std::string_view> comparisons in both orders.
  const std::optional<std::string_view> std_null = std::nullopt;
  const std::optional<std::string_view> std_int = std::string_view{"INTEGER"};
  EXPECT_TRUE(empty_opt == std_null);
  EXPECT_TRUE(std_null == empty_opt);
  EXPECT_FALSE(empty_opt != std_null);
  EXPECT_FALSE(std_null != empty_opt);
  EXPECT_FALSE(empty_opt == std_int);
  EXPECT_FALSE(std_int == empty_opt);
  EXPECT_FALSE(text == std_null);
  EXPECT_FALSE(std_null == text);
  EXPECT_TRUE(text == std_int);
  EXPECT_TRUE(std_int == text);

  text.reset();
  EXPECT_FALSE(text.has_value());

  CompactOptionalBoundId<BoundExpressionIdTag> expr_id;
  const std::optional<BoundExpressionId> std_expr_null = std::nullopt;
  const std::optional<BoundExpressionId> std_expr_val = BoundExpressionId{7U};
  EXPECT_FALSE(expr_id.has_value());
  EXPECT_EQ(std::nullopt, expr_id);
  EXPECT_TRUE(expr_id == std_expr_null);
  EXPECT_TRUE(std_expr_null == expr_id);
  EXPECT_FALSE(expr_id != std_expr_null);
  EXPECT_FALSE(std_expr_null != expr_id);
  EXPECT_FALSE(expr_id == std_expr_val);
  EXPECT_FALSE(std_expr_val == expr_id);
  expr_id = BoundExpressionId{7U};
  EXPECT_TRUE(expr_id == std_expr_val);
  EXPECT_TRUE(std_expr_val == expr_id);
  EXPECT_FALSE(expr_id == std_expr_null);
  EXPECT_FALSE(std_expr_null == expr_id);
  expr_id = BoundExpressionId{0U};
  EXPECT_TRUE(expr_id.has_value());
  EXPECT_EQ(BoundExpressionId{0U}, expr_id);
  EXPECT_EQ(0U, expr_id->value());
  expr_id = BoundExpressionId{std::numeric_limits<std::uint32_t>::max() - 1U};
  EXPECT_TRUE(expr_id.has_value());
  EXPECT_EQ(std::numeric_limits<std::uint32_t>::max() - 1U, (*expr_id).value());
  expr_id.reset();
  EXPECT_FALSE(expr_id.has_value());

  CompactOptionalCatalogId<TableId> table_id;
  const std::optional<TableId> std_tbl_null = std::nullopt;
  const std::optional<TableId> std_tbl_val = TableId{42U};
  EXPECT_FALSE(table_id.has_value());
  EXPECT_EQ(std::nullopt, table_id);
  EXPECT_TRUE(table_id == std_tbl_null);
  EXPECT_TRUE(std_tbl_null == table_id);
  EXPECT_FALSE(table_id != std_tbl_null);
  EXPECT_FALSE(std_tbl_null != table_id);
  EXPECT_FALSE(table_id == std_tbl_val);
  EXPECT_FALSE(std_tbl_val == table_id);
  table_id = TableId{42U};
  EXPECT_TRUE(table_id.has_value());
  EXPECT_EQ(TableId{42U}, table_id);
  EXPECT_TRUE(table_id == std_tbl_val);
  EXPECT_TRUE(std_tbl_val == table_id);
  EXPECT_FALSE(table_id == std_tbl_null);
  EXPECT_FALSE(std_tbl_null == table_id);
  EXPECT_EQ(42U, (*table_id).value);
  table_id = TableId{std::numeric_limits<std::uint32_t>::max() - 1U};
  EXPECT_TRUE(table_id.has_value());
  EXPECT_EQ(std::numeric_limits<std::uint32_t>::max() - 1U, (*table_id).value);
  table_id.reset();
  EXPECT_FALSE(table_id.has_value());
}

TEST(Binder, FastNameResolutionPreservesAmbiguityAliasesRowidAndRecycledMetadata) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  // Duplicate aliases must still be rejected as ambiguous.
  ExpectBindError("SELECT a.id FROM Items a JOIN Items a ON a.id = a.id", catalog,
                  BindErrorCode::AmbiguousColumn, "ambiguous column name: a.id");

  // Original table name must not match when aliased.
  ExpectBindError("SELECT Items.id FROM Items a", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: Items.id");

  // Unique-qualifier join implicit rowid (_rowid_), explicit shadowing column (rowid),
  // and USING merged columns still resolve cleanly.
  const BoundSelect join_rowid = BindOrThrow(
      "SELECT a._rowid_, a.rowid, b.Name FROM Items a JOIN Items b ON a.id = b.id", catalog);
  ASSERT_EQ(3U, join_rowid.result_columns().size());
  EXPECT_EQ("id", join_rowid.result_columns()[0].name);
  EXPECT_EQ("Items", join_rowid.result_columns()[0].table_name);
  EXPECT_EQ("rowid", join_rowid.result_columns()[1].name);
  EXPECT_EQ("TEXT", join_rowid.result_columns()[1].declared_type);
  EXPECT_EQ("Name", join_rowid.result_columns()[2].name);
  EXPECT_EQ("TEXT", join_rowid.result_columns()[2].declared_type);

  const BoundSelect using_join =
      BindOrThrow("SELECT id, a.Name, b.Score FROM Items a JOIN Items b USING(id)", catalog);
  ASSERT_EQ(3U, using_join.result_columns().size());
  EXPECT_EQ("id", using_join.result_columns()[0].name);
  EXPECT_EQ("INTEGER", using_join.result_columns()[0].declared_type);

  // Correlated outer unique-qualifier reference, unaliased subquery, parenthesized join,
  // sqlite_schema qualification, and compound query mixing complex + simple cores with ORDER BY.
  const BoundSelect correlated = BindOrThrow(
      "SELECT a.id FROM Items a WHERE EXISTS (SELECT 1 FROM Items b WHERE b.id = a.id)", catalog);
  ASSERT_EQ(1U, correlated.result_columns().size());
  EXPECT_EQ("id", correlated.result_columns()[0].name);

  const BoundSelect unaliased_sub =
      BindOrThrow("SELECT id FROM (SELECT id FROM Items) WHERE id > 0", catalog);
  ASSERT_EQ(1U, unaliased_sub.result_columns().size());
  EXPECT_EQ("INTEGER", unaliased_sub.result_columns()[0].declared_type);

  const BoundSelect paren_join =
      BindOrThrow("SELECT a.id, b.Name FROM (Items a JOIN Items b ON a.id = b.id)", catalog);
  ASSERT_EQ(2U, paren_join.result_columns().size());
  EXPECT_EQ("id", paren_join.result_columns()[0].name);
  EXPECT_EQ("Name", paren_join.result_columns()[1].name);

  const BoundSelect schema_qual =
      BindOrThrow("SELECT sqlite_schema.name FROM sqlite_schema", catalog);
  ASSERT_EQ(1U, schema_qual.result_columns().size());
  EXPECT_EQ("TEXT", schema_qual.result_columns()[0].declared_type);

  const BoundSelect compound_mixed = BindOrThrow(
      "SELECT a.id FROM Items a JOIN Items b USING(id) "
      "UNION ALL SELECT id FROM Items ORDER BY 1",
      catalog);
  ASSERT_EQ(1U, compound_mixed.result_columns().size());
  EXPECT_EQ("id", compound_mixed.result_columns()[0].name);

  // End-to-end empty declared_type ("") vs absent (nullopt) through catalog-direct & CTE paths.
  {
    CatalogInput dt_input{
        .schema_name = "main",
        .version = CatalogVersion{.schema_cookie = 1, .generation = 1},
    };
    dt_input.definitions.push_back(ParseTree("CREATE TABLE DtTest(a INTEGER PRIMARY KEY, b, c)"));
    dt_input.tables.push_back(CatalogTableInput{
        .definition = SchemaDefinitionId{0},
        .name = "DtTest",
        .root_page = RootPageId{2},
        .columns =
            {
                CatalogColumnInput{.name = "a", .declared_type = "INTEGER", .primary_key = true},
                CatalogColumnInput{.name = "b", .declared_type = std::optional<std::string>{""}},
                CatalogColumnInput{.name = "c", .declared_type = std::nullopt},
            },
        .rowid_alias = ColumnId{0},
    });
    const CatalogSnapshotPtr dt_cat = CatalogSnapshot::Create(std::move(dt_input)).value();
    const BoundSelect direct = BindOrThrow("SELECT a, b, c FROM DtTest", dt_cat);
    ASSERT_EQ(3U, direct.result_columns().size());
    EXPECT_EQ("INTEGER", direct.result_columns()[0].declared_type);
    EXPECT_TRUE(direct.result_columns()[1].declared_type.has_value());
    EXPECT_EQ("", direct.result_columns()[1].declared_type);
    EXPECT_FALSE(direct.result_columns()[2].declared_type.has_value());

    const BoundSelect via_cte =
        BindOrThrow("WITH cte AS (SELECT a, b, c FROM DtTest) SELECT a, b, c FROM cte", dt_cat);
    ASSERT_EQ(3U, via_cte.result_columns().size());
    EXPECT_EQ("INTEGER", via_cte.result_columns()[0].declared_type);
    EXPECT_TRUE(via_cte.result_columns()[1].declared_type.has_value());
    EXPECT_EQ("", via_cte.result_columns()[1].declared_type);
    EXPECT_FALSE(via_cte.result_columns()[2].declared_type.has_value());
  }

  // Recycled storage preserves catalog and non-catalog column metadata & max_aggregate_arg_count.
  SyntaxTree::RecycledStorage syn_pool;
  BoundSelect::RecycledStorage bind_pool;
  const auto bind_reusing = [&](std::string_view sql) {
    ParseResult parsed = ParseOneReusing(syn_pool, Utf8View{sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      throw std::runtime_error{"failed to parse SQL in reuse test"};
    }
    BindSelectResult bound = BindSelectStatementReusing(bind_pool, std::move(*parsed->tree),
                                                        catalog, BindEnvironment::Core());
    if (!bound.has_value()) {
      throw std::runtime_error{bound.error().detail};
    }
    return std::move(*bound);
  };

  BoundSelect first = bind_reusing(
      "WITH sub AS (SELECT id, Name, Score FROM Items WHERE id > 0) "
      "SELECT id, Name, group_concat(Name, ','), COUNT(*) FROM sub GROUP BY id, Name");
  ASSERT_EQ(4U, first.result_columns().size());
  EXPECT_EQ("INTEGER", first.result_columns()[0].declared_type);
  EXPECT_EQ("Items", first.result_columns()[0].table_name);
  EXPECT_EQ("id", first.result_columns()[0].origin_name);
  EXPECT_EQ("TEXT", first.result_columns()[1].declared_type);
  EXPECT_EQ("Items", first.result_columns()[1].table_name);
  EXPECT_EQ("Name", first.result_columns()[1].origin_name);
  EXPECT_EQ(2U, first.max_aggregate_arg_count());
  bind_pool = std::move(first).ReleaseStorageForReuse(&syn_pool);

  BoundSelect second = bind_reusing("SELECT Name, Score FROM Items WHERE id = 1");
  ASSERT_EQ(2U, second.result_columns().size());
  EXPECT_EQ("TEXT", second.result_columns()[0].declared_type);
  EXPECT_EQ("main", second.result_columns()[0].database_name);
  EXPECT_EQ("Items", second.result_columns()[0].table_name);
  EXPECT_EQ("Name", second.result_columns()[0].origin_name);
  EXPECT_EQ(0U, second.max_aggregate_arg_count());
  bind_pool = std::move(second).ReleaseStorageForReuse(&syn_pool);

  const BoundSelect third = bind_reusing(
      "WITH s AS (SELECT id, Score FROM Items) "
      "SELECT id, SUM(Score) FROM s GROUP BY id");
  ASSERT_EQ(2U, third.result_columns().size());
  EXPECT_EQ("INTEGER", third.result_columns()[0].declared_type);
  EXPECT_EQ("Items", third.result_columns()[0].table_name);
  EXPECT_EQ("id", third.result_columns()[0].origin_name);
  EXPECT_EQ(1U, third.max_aggregate_arg_count());
}

TEST(BoundSelectTest, AggregateWorkStorageReuseOverflowAndSimpleCallSyntaxHeight) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  // Sibling aggregates within one expression reuse the primary AggregateWorkStorage slot, and
  // simple-call binary expressions exercise ExpressionSyntaxHeight fast paths.
  const BoundSelect siblings = BindOrThrow(
      "SELECT SUM(Score) + COUNT(*) + MIN(Items.Score) + MAX(Score), "
      "       SUM(Score) FILTER (WHERE id > 0), "
      "       group_concat(Name, ',' ORDER BY id DESC) "
      "FROM Items GROUP BY id HAVING COUNT(*) > 0 AND SUM(Items.Score) >= 0",
      catalog);
  ASSERT_EQ(3U, siblings.result_columns().size());
  EXPECT_GE(siblings.aggregate_invocations().size(), 6U);

  // Nested aggregate misuse exercises AggregateWorkStorage overflow (depth >= 2) and unwinds
  // cleanly without corrupting subsequent recycled bindings.
  SyntaxTree::RecycledStorage syn_pool;
  BoundSelect::RecycledStorage bind_pool;
  const auto try_bind = [&](std::string_view sql) {
    ParseResult parsed = ParseOneReusing(syn_pool, Utf8View{sql});
    EXPECT_TRUE(parsed.has_value() && parsed->tree.has_value());
    return BindSelectStatementReusing(bind_pool, std::move(*parsed->tree), catalog,
                                      BindEnvironment::Core());
  };
  for (const std::string_view bad_sql : {
           std::string_view{"SELECT SUM(COUNT(Score)) FROM Items"},
           std::string_view{"SELECT SUM(AVG(COUNT(Score))) FROM Items"},
           std::string_view{"SELECT SUM(COUNT(*)) + MAX(MIN(Score)) FROM Items"},
       }) {
    SCOPED_TRACE(bad_sql);
    auto failed = try_bind(bad_sql);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(BindErrorCode::AggregateMisuse, failed.error().code);
  }

  // Re-entrant BindExpressionLoopCore via scalar subquery inside an aggregate argument.
  auto reentrant =
      try_bind("SELECT SUM((SELECT MAX(i.Score) FROM Items i WHERE i.id = o.id)) FROM Items o");
  ASSERT_TRUE(reentrant.has_value()) << reentrant.error().detail;
  EXPECT_EQ(1U, reentrant->result_columns().size());
  bind_pool = std::move(*reentrant).ReleaseStorageForReuse(&syn_pool);

  // Verify ExpressionSyntaxHeight fast path for simple function calls and binary expressions
  // matches canonical depth accounting (e.g. COUNT(*) has height 2, SUM(Items.Score) height 3,
  // COUNT(*) > 0 height 3) across nested SELECT cumulative resolution height boundaries.
  std::string inner_count = "SELECT COUNT(*) FROM Items";
  std::string inner_qual = "SELECT SUM(Items.Score) FROM Items";
  std::string inner_having = "SELECT id FROM Items GROUP BY id HAVING COUNT(*) > 0";
  for (std::size_t depth = 0; depth < 40U; ++depth) {
    inner_count = "SELECT (" + inner_count + ")";
    inner_qual = "SELECT (" + inner_qual + ")";
    inner_having = "SELECT (" + inner_having + ")";
  }
  EXPECT_TRUE(BindSelectStatement(ParseTree(inner_count), catalog).has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree(inner_qual), catalog).has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree(inner_having), catalog).has_value());

  std::string deep_count = "SELECT COUNT(*) FROM Items";
  for (std::size_t depth = 0; depth < 44U; ++depth) {
    deep_count = "SELECT (" + deep_count + ")";
  }
  const auto deep_bound = BindSelectStatement(ParseTree(deep_count), catalog);
  ASSERT_FALSE(deep_bound.has_value());
  EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, deep_bound.error().code);
}

}  // namespace
}  // namespace modern_sqlite
