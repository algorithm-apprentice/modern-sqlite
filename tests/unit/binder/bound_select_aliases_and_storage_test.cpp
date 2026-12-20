#include "tests/unit/binder/bound_select_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace binder_test_support;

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
