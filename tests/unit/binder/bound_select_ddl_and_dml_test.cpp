#include "tests/unit/binder/bound_select_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace binder_test_support;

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
}  // namespace
}  // namespace modern_sqlite
