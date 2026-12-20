#include "tests/unit/binder/bound_select_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace binder_test_support;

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
}  // namespace
}  // namespace modern_sqlite
