#include "modern_sqlite/session/write_session.hpp"
#include "tests/unit/session/read_session_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace read_session_test_support;

TEST(ReadSession, KeepsReplayTemplateNamesOutsideDiscardedConsumers) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT (SELECT sum(Id)) AS x FROM items o "
           "HAVING EXISTS(SELECT 100 AS Id ORDER BY x)",
           "SELECT (SELECT sum(Id)) AS x FROM items o "
           "HAVING EXISTS(SELECT 100 AS Id ORDER BY (SELECT x))",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    for (int execution = 0; execution < 2; ++execution) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(10, IntegerValue(statement.row()[0]));
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Reset());
    }
    RequireStatus(statement.Finalize());
  }
}

TEST(ReadSession, PreservesScalarEmptyGroupingSetLimitAndOffsetSemantics) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT (SELECT id FROM items WHERE 0),"
                       "(SELECT count() FROM items WHERE 0),"
                       "EXISTS(SELECT count() FROM items WHERE 0),"
                       "EXISTS(SELECT count() FROM items WHERE 0 GROUP BY name),"
                       "(SELECT id FROM model_rows ORDER BY id DESC LIMIT 2 OFFSET 1),"
                       "(SELECT 1 UNION SELECT 2 ORDER BY 1 DESC),"
                       "(SELECT 8 LIMIT 0),(VALUES((SELECT id FROM items)))");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(SqlValueType::Null, statement.row()[0].type());
  EXPECT_EQ(0, IntegerValue(statement.row()[1]));
  EXPECT_EQ(1, IntegerValue(statement.row()[2]));
  EXPECT_EQ(0, IntegerValue(statement.row()[3]));
  EXPECT_EQ(31, IntegerValue(statement.row()[4]));
  EXPECT_EQ(2, IntegerValue(statement.row()[5]));
  EXPECT_EQ(SqlValueType::Null, statement.row()[6].type());
  EXPECT_EQ(1, IntegerValue(statement.row()[7]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, KeepsUnreachedSubqueryCallsLazyAndResetsBoundValues) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement lazy =
      PrepareStatement(session, "SELECT coalesce(5,(SELECT abs(-9223372036854775808))) FROM items");
  for (std::size_t row = 0; row < 4U; ++row) {
    ASSERT_EQ(ReadStep::Row, TakeValue(lazy.Step()));
    EXPECT_EQ(5, IntegerValue(lazy.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(lazy.Step()));
  ReadStatement empty = PrepareStatement(
      session, "SELECT id FROM items WHERE 0 AND (SELECT abs(-9223372036854775808))");
  EXPECT_EQ(ReadStep::Done, TakeValue(empty.Step()));
  ReadStatement bound = PrepareStatement(session, "SELECT (SELECT ?1) FROM items");
  RequireStatus(bound.Bind(1, SqlValue::Integer(9)));
  ASSERT_EQ(ReadStep::Row, TakeValue(bound.Step()));
  EXPECT_EQ(9, IntegerValue(bound.row()[0]));
  RequireStatus(bound.Reset());
  RequireStatus(bound.Bind(1, SqlValue::Integer(17)));
  for (std::size_t row = 0; row < 4U; ++row) {
    ASSERT_EQ(ReadStep::Row, TakeValue(bound.Step()));
    EXPECT_EQ(17, IntegerValue(bound.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(bound.Step()));
}

TEST(ReadSession, PreservesNativeConstructionTimeSubqueryFlags) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session, "SELECT 7 WHERE ((SELECT abs(-9223372036854775808)) COLLATE BINARY) OR abs(1)");
  const auto failed = statement.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
}

TEST(ReadSession, PreservesNativeSingletonMembershipQueryFlags) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session, "SELECT 7 WHERE (SELECT abs(-9223372036854775808)) IN (NULL)");
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  for (const std::string_view operation : {" IN ", " NOT IN "}) {
    for (const std::string_view rhs : {"NULL", "NULL COLLATE BINARY", "?1"}) {
      SCOPED_TRACE(operation);
      SCOPED_TRACE(rhs);
      ReadStatement nullable =
          PrepareStatement(session, "SELECT 7 WHERE (SELECT abs(-9223372036854775808))" +
                                        std::string{operation} + "(" + std::string{rhs} + ")");
      if (rhs == "?1") {
        RequireStatus(nullable.Bind(1, SqlValue{}));
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(nullable.Step()));
      if (rhs == "?1") {
        RequireStatus(nullable.Reset());
        RequireStatus(nullable.Bind(1, SqlValue::Integer(1)));
        const auto failed = nullable.Step();
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(ErrorCode::Generic, failed.error().code());
        EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
      }
    }
  }
}

TEST(ReadSession, SimplifiesNestedNativeLogicalTruthBeforeValueEvaluation) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  struct Case {
    std::string_view sql;
    std::int64_t expected;
  };
  const std::array cases{
      Case{"SELECT abs(-9223372036854775808) OR (0 OR 1)", 1},
      Case{"SELECT (1 OR 1) OR abs(-9223372036854775808)", 1},
      Case{"SELECT 7 WHERE abs(-9223372036854775808) OR (0 OR 1)", 7},
      Case{"SELECT iif(abs(-9223372036854775808) OR (0 OR 1),7,8)", 7},
      Case{"SELECT (0 OR 1) AS yes FROM Items WHERE "
           "abs(-9223372036854775808) OR yes LIMIT 1",
           1},
      Case{"SELECT (0 OR 1) AS yes FROM Items WHERE "
           "(SELECT abs(-9223372036854775808) OR yes) LIMIT 1",
           1},
      Case{"SELECT abs(-9223372036854775808) OR ((SELECT 0) OR 1)", 1},
      Case{"SELECT abs(-9223372036854775808) OR (0 OR 1) FROM Items GROUP BY (0 OR 1)", 1},
      Case{"SELECT (0 OR 1) AS g FROM Items GROUP BY g "
           "ORDER BY abs(-9223372036854775808) OR g",
           1},
      Case{"SELECT 1 FROM Items a LEFT JOIN Items b "
           "ON (0 OR 1) OR abs(-9223372036854775808) LIMIT 1",
           1},
      Case{"SELECT 1 FROM Items a JOIN Items b "
           "ON abs(-9223372036854775808) OR (0 OR 1) LIMIT 1",
           1},
      Case{"SELECT 1 FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR (0 OR 1) WHERE b.id IS NOT NULL LIMIT 1",
           1},
      Case{"SELECT (0 OR 1) AS yes FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR yes LIMIT 1",
           1},
      Case{"SELECT 1 FROM Items a LEFT JOIN Items b "
           "ON 1 IN (abs(-9223372036854775808) OR (0 OR 1)) "
           "WHERE b.id IS NOT NULL LIMIT 1",
           1},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    ReadStatement statement = PrepareStatement(session, test.sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test.expected, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, RetainsNativeRecursiveTruthBarriersAndUnvisitedOnFlags) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  for (const std::string_view sql : {
           "SELECT abs(-9223372036854775808) OR ((0 OR 1) COLLATE BINARY)",
           "SELECT abs(-9223372036854775808) OR +(0 OR 1)",
           "SELECT abs(-9223372036854775808) OR likely(0 OR 1)",
           "SELECT abs(1) OR abs(-9223372036854775808)",
           "SELECT 1 FROM Items a LEFT JOIN Items b "
           "ON abs(-9223372036854775808) OR (0 OR 1) LIMIT 1",
           "SELECT 1 FROM Items a LEFT JOIN Items b "
           "ON 1 IN (abs(-9223372036854775808) OR (0 OR 1),2) "
           "WHERE b.id IS NOT NULL LIMIT 1",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
    EXPECT_TRUE(statement.row().empty());
  }
}

TEST(ReadSession, PreservesTheNativeRecursiveLogicalDepthOnTheDefaultStack) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  for (const bool selected : {false, true}) {
    SCOPED_TRACE(selected);
    std::string sql = "SELECT ?1";
    for (std::size_t term = 1; term < kMaximumExpressionConstructionDepth; ++term) {
      sql += selected ? " OR 0" : " OR ?1";
    }
    ReadStatement statement = PrepareStatement(session, sql);
    for (const std::int64_t value : {0, 2}) {
      RequireStatus(statement.Bind(1, SqlValue::Integer(value)));
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(value == 0 ? 0 : 1, IntegerValue(statement.row()[0]));
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Reset());
    }
    RequireStatus(statement.Bind(1, SqlValue{}));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(SqlValueType::Null, statement.row()[0].type());
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    sql += " OR ?1";
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  }
}

TEST(ReadSession, RetainsNativeLikelihoodAndCollationValueBarriers) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  struct Case {
    std::string_view sql;
    bool incoming;
  };
  const std::array cases{
      Case{"VALUES(0),(abs(-9223372036854775808) OR likely(0 OR 1))", true},
      Case{"VALUES(0),(abs(-9223372036854775808) OR unlikely(0 OR 1))", true},
      Case{"VALUES(0),(abs(-9223372036854775808) OR likelihood(0 OR 1,0.25))", true},
      Case{"VALUES(0),(abs(-9223372036854775808) OR likelihood(0 OR 1,99))", true},
      Case{"VALUES(0),(abs(-9223372036854775808) AND likely(0 OR 0))", true},
      Case{"VALUES(0),(iif(likely(NULL AND abs(-9223372036854775808)),7,8))", true},
      Case{"VALUES(0),(iif(unlikely(NULL AND abs(-9223372036854775808)),7,8))", true},
      Case{"VALUES(0),(iif(likelihood(NULL AND abs(-9223372036854775808),99),7,8))", true},
      Case{"VALUES(0),(iif((NULL AND abs(-9223372036854775808)) COLLATE BINARY,7,8))", true},
      Case{"SELECT iif(likely(NULL AND abs(-9223372036854775808)),7,8)", false},
      Case{"SELECT iif(unlikely(NULL AND abs(-9223372036854775808)),7,8)", false},
      Case{"SELECT iif(likelihood(NULL AND abs(-9223372036854775808),0.25),7,8)", false},
      Case{"SELECT iif((NULL AND abs(-9223372036854775808)) COLLATE BINARY,7,8)", false},
      Case{"VALUES(iif(likely(NULL AND abs(-9223372036854775808)),7,8)),(0)", false},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    ReadStatement statement = PrepareStatement(session, test.sql);
    if (test.incoming) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(0, IntegerValue(statement.row()[0]));
    }
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
    EXPECT_TRUE(statement.row().empty());
  }
  ReadStatement plain =
      PrepareStatement(session, "SELECT iif(NULL AND abs(-9223372036854775808),7,8)");
  ASSERT_EQ(ReadStep::Row, TakeValue(plain.Step()));
  EXPECT_EQ(8, IntegerValue(plain.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(plain.Step()));
  for (const std::string_view sql : {
           "SELECT 8 WHERE likely(NULL AND abs(-9223372036854775808))",
           "SELECT 8 WHERE (NULL AND abs(-9223372036854775808)) COLLATE BINARY",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
  ReadStatement omitted =
      PrepareStatement(session, "VALUES(0),(likely(abs(-9223372036854775808)) OR (0 OR 1))");
  ASSERT_EQ(ReadStep::Row, TakeValue(omitted.Step()));
  EXPECT_EQ(0, IntegerValue(omitted.row()[0]));
  ASSERT_EQ(ReadStep::Row, TakeValue(omitted.Step()));
  EXPECT_EQ(1, IntegerValue(omitted.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(omitted.Step()));
}

TEST(ReadSession, PreservesTheExistingWrapperValueDepthOnTheDefaultStack) {
  constexpr std::size_t wrapper_depth = kMaximumParserRecursionDepth - 2U;
  struct Wrapper {
    std::string_view prefix;
    std::string_view suffix;
  };
  const std::array wrappers{
      Wrapper{"likely(", ")"},     Wrapper{"abs(", ")"},     Wrapper{"coalesce(", ",NULL)"},
      Wrapper{"iif(1,", ",NULL)"}, Wrapper{"iif(", ",1,0)"}, Wrapper{"iif(0,NULL,", ")"},
      Wrapper{"iif(1,", ")"},      Wrapper{"iif(", ",1)"},
  };
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  for (const Wrapper& wrapper : wrappers) {
    SCOPED_TRACE(wrapper.prefix);
    for (const bool incoming : {false, true}) {
      SCOPED_TRACE(incoming);
      const auto make_sql = [&](std::size_t depth) {
        std::string sql = incoming ? "VALUES(0),(iif(" : "SELECT iif(";
        for (std::size_t count = 0; count < depth; ++count) {
          sql += wrapper.prefix;
        }
        sql += "?1";
        for (std::size_t count = 0; count < depth; ++count) {
          sql += wrapper.suffix;
        }
        sql += ",7,8)";
        if (incoming) {
          sql += ')';
        }
        return sql;
      };
      ReadStatement statement = PrepareStatement(session, make_sql(wrapper_depth));
      for (const auto& value : {SqlValue::Integer(0), SqlValue::Integer(2), SqlValue{}}) {
        RequireStatus(statement.Bind(1, value));
        if (incoming) {
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          EXPECT_EQ(0, IntegerValue(statement.row()[0]));
        }
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        EXPECT_EQ(value.type() == SqlValueType::Integer && value.integer_value() != 0 ? 7 : 8,
                  IntegerValue(statement.row()[0]));
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        RequireStatus(statement.Reset());
      }
      for (const std::size_t rejected_depth : {wrapper_depth + 1U, std::size_t{830}}) {
        SCOPED_TRACE(rejected_depth);
        const auto rejected = session.Prepare(Utf8View{make_sql(rejected_depth)});
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(ErrorCode::TooLarge, rejected.error().code());
      }
    }
  }
}

TEST(ReadSession, PreservesMixedConditionalAndArithmeticDepthOnTheDefaultStack) {
  std::string sql = "SELECT ";
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    sql += "iif(";
  }
  sql += "?1";
  for (std::size_t depth = 0; depth < 480U; ++depth) {
    sql += "+0";
  }
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    sql += ",1,0)";
  }
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement = PrepareStatement(session, sql);
  for (const auto& value : {SqlValue::Integer(0), SqlValue::Integer(2), SqlValue{}}) {
    RequireStatus(statement.Bind(1, value));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(value.type() == SqlValueType::Integer && value.integer_value() != 0 ? 1 : 0,
              IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
}

TEST(ReadSession, PreservesMixedOrderedAggregateDepthOnTheDefaultStack) {
  std::string argument;
  for (std::size_t depth = 0; depth < 500U; ++depth) {
    argument += "abs(";
  }
  argument += "?1";
  for (std::size_t depth = 0; depth < 480U; ++depth) {
    argument += "+0";
  }
  argument.append(500U, ')');
  const std::string aggregate = "group_concat(" + argument + " ORDER BY " + argument + ')';
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  ReadStatement statement = PrepareStatement(session, "SELECT " + aggregate + ',' + aggregate);
  for (const auto& value : {SqlValue::Integer(0), SqlValue::Integer(2), SqlValue{}}) {
    RequireStatus(statement.Bind(1, value));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    ASSERT_EQ(2U, statement.row().size());
    for (const auto& result : statement.row()) {
      if (value.type() == SqlValueType::Null) {
        EXPECT_EQ(SqlValueType::Null, result.type());
      } else {
        EXPECT_EQ(value.integer_value() == 0 ? "0" : "2", TextValue(result));
      }
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
}

TEST(ReadSession, ShortCircuitsNativeQueryLogicalValues) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session, "SELECT (SELECT abs(-9223372036854775808)) OR abs(1)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  for (const std::string_view sql : {
           "SELECT abs(1) OR (SELECT abs(-9223372036854775808))",
           "SELECT (SELECT 1) OR (SELECT abs(-9223372036854775808))",
           "SELECT (+(SELECT abs(-9223372036854775808))) OR abs(1)",
           "SELECT likely((SELECT abs(-9223372036854775808))) OR abs(1)",
           "SELECT 12.5 OR (SELECT abs(-9223372036854775808))",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement skipped = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(skipped.Step()));
    EXPECT_EQ(1, IntegerValue(skipped.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(skipped.Step()));
  }
  for (const std::string_view sql : {
           "SELECT (SELECT abs(-9223372036854775808)) AND abs(0)",
           "SELECT abs(0) AND (SELECT abs(-9223372036854775808))",
           "SELECT (SELECT 0) AND (SELECT abs(-9223372036854775808))",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement skipped = PrepareStatement(session, sql);
    ASSERT_EQ(ReadStep::Row, TakeValue(skipped.Step()));
    EXPECT_EQ(0, IntegerValue(skipped.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(skipped.Step()));
  }
  ReadStatement nullable =
      PrepareStatement(session,
                       "SELECT NULL OR (SELECT 0),NULL AND (SELECT 1),"
                       "(SELECT NULL) AND (SELECT 0),(SELECT NULL) OR (SELECT 1)");
  ASSERT_EQ(ReadStep::Row, TakeValue(nullable.Step()));
  EXPECT_EQ(SqlValueType::Null, nullable.row()[0].type());
  EXPECT_EQ(SqlValueType::Null, nullable.row()[1].type());
  EXPECT_EQ(0, IntegerValue(nullable.row()[2]));
  EXPECT_EQ(1, IntegerValue(nullable.row()[3]));
  EXPECT_EQ(ReadStep::Done, TakeValue(nullable.Step()));
}

TEST(ReadSession, RetainsNativeLogicalQueryValueErrorsAndWrapperBarriers) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::string_view sql : {
           "SELECT (SELECT abs(-9223372036854775808)) OR (SELECT 1)",
           "SELECT NULL OR (SELECT abs(-9223372036854775808))",
           "SELECT NULL AND (SELECT abs(-9223372036854775808))",
           "SELECT ((SELECT abs(-9223372036854775808)) COLLATE BINARY) OR abs(1)",
           "SELECT abs(1) OR ((SELECT abs(-9223372036854775808)) COLLATE BINARY)",
           "SELECT abs(1) OR abs(-9223372036854775808)",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement required = PrepareStatement(session, sql);
    const auto failed = required.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
    EXPECT_TRUE(required.row().empty());
  }
  for (const std::string_view sql : {
           "SELECT abs(1) OR (SELECT missing_name)",
           "SELECT abs(1) OR (SELECT 1,2)",
           "SELECT abs(1) OR (SELECT 0x10000000000000000)",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = session.Prepare(Utf8View{sql});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  }
}

TEST(ReadSession, ResetsSkippedLogicalQueriesAfterSourceAndStatementMoves) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  std::string sql = "SELECT (SELECT abs(?1)) OR ?2";
  ReadStatement statement = PrepareStatement(session, sql);
  sql.assign(sql.size(), 'x');
  RequireStatus(statement.Bind(1, SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  ReadStatement moved = std::move(statement);
  RequireStatus(moved.Reset());
  RequireStatus(moved.Bind(1, SqlValue::Integer(0)));
  RequireStatus(moved.Bind(2, SqlValue::Integer(0)));
  ASSERT_EQ(ReadStep::Row, TakeValue(moved.Step()));
  EXPECT_EQ(0, IntegerValue(moved.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(moved.Step()));
  RequireStatus(moved.Reset());
  RequireStatus(moved.Bind(1, SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  RequireStatus(moved.Bind(2, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(moved.Step()));
  EXPECT_EQ(1, IntegerValue(moved.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(moved.Step()));
}

TEST(ReadSession, PreservesTheNativeQueryLogicalValueDepthBoundary) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  std::string sql = "SELECT (SELECT 1)";
  for (std::size_t term = 0; term < kMaximumExpressionConstructionDepth - 3U; ++term) {
    sql.append(" OR ?1");
  }
  ReadStatement statement = PrepareStatement(session, sql);
  for (const std::int64_t value : {1, 0}) {
    RequireStatus(statement.Bind(1, SqlValue::Integer(value)));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(1, IntegerValue(statement.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
  sql.append(" OR ?1");
  const auto rejected = session.Prepare(Utf8View{sql});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
}

TEST(ReadSession, PreservesNativeHavingConstructionShape) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT id FROM items GROUP BY id "
                       "HAVING (SELECT abs(-9223372036854775808)) AND count() AND count()=0");
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  for (const std::string_view sql : {
           "SELECT id FROM items GROUP BY id "
           "HAVING (SELECT abs(-9223372036854775808)) AND (count() AND count()=0)",
           "SELECT id,(SELECT abs(-9223372036854775808)) AS q FROM items GROUP BY id "
           "HAVING q AND (count() AND count()=0)",
           "SELECT id FROM items GROUP BY id "
           "HAVING id>0 AND (SELECT abs(-9223372036854775808)) AND count() AND count()=0",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement skipped = PrepareStatement(session, sql);
    EXPECT_EQ(ReadStep::Done, TakeValue(skipped.Step()));
  }
  for (const std::string_view sql : {
           "SELECT id,(SELECT abs(-9223372036854775808)) AS q FROM items GROUP BY id "
           "HAVING q AND count() AND count()=0",
           "SELECT id,(SELECT abs(-9223372036854775808)) AS q FROM items GROUP BY id "
           "HAVING id>0 AND q AND count() AND count()=0",
           "SELECT id FROM items GROUP BY id "
           "HAVING (SELECT abs(-9223372036854775808)) AND count() AND count()>0",
       }) {
    SCOPED_TRACE(sql);
    ReadStatement required = PrepareStatement(session, sql);
    const auto failed = required.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
  }
}

TEST(ReadSession, PreservesNativeHavingAtTheExpressionDepthBoundary) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::string_view value : {"1", "count()"}) {
    SCOPED_TRACE(value);
    std::string sql = "SELECT id FROM items GROUP BY id HAVING " + std::string{value};
    for (std::size_t term = 1; term < kMaximumExpressionConstructionDepth; ++term) {
      sql.append(" AND ").append(value);
    }
    ReadStatement statement = PrepareStatement(session, sql);
    for (std::int64_t id = 1; id <= 4; ++id) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, PreservesNativeAliasQueryFlagsAndResetStateAfterStatementMoves) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const std::string_view predicate : {
           "+q OR id",
           "likely(q) OR id",
           "(q+0) OR id",
           "(q COLLATE BINARY) OR id",
           "q=NULL",
           "NULL=q",
           "q=coalesce(NULL,NULL)",
       }) {
    SCOPED_TRACE(predicate);
    ReadStatement statement = PrepareStatement(
        session, "SELECT (SELECT abs(-9223372036854775808)) AS q FROM items WHERE id=1 AND (" +
                     std::string{predicate} + ") LIMIT 1 OFFSET 1");
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
    EXPECT_TRUE(statement.row().empty());
  }
  ReadStatement direct =
      PrepareStatement(session,
                       "SELECT (SELECT abs(-9223372036854775808)) AS q FROM items "
                       "WHERE id=1 AND (q OR id) LIMIT 1 OFFSET 1");
  EXPECT_EQ(ReadStep::Done, TakeValue(direct.Step()));
  ReadStatement reusable =
      PrepareStatement(session, "SELECT ?1 WHERE ((SELECT abs(?2)) COLLATE BINARY) OR abs(1)");
  RequireStatus(reusable.Bind(1, SqlValue::Integer(7)));
  RequireStatus(reusable.Bind(2, SqlValue::Integer(0)));
  ASSERT_EQ(ReadStep::Row, TakeValue(reusable.Step()));
  EXPECT_EQ(7, IntegerValue(reusable.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(reusable.Step()));
  ReadStatement moved = std::move(reusable);
  RequireStatus(moved.Reset());
  RequireStatus(moved.Bind(2, SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  const auto failed = moved.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
  EXPECT_TRUE(moved.row().empty());
}

TEST(ReadSession, KeepsParentAndChildAggregateCursorScopesDisjoint) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT sum((SELECT id FROM items WHERE id=2)),"
                                             "(SELECT sum(id) FROM items),count() FROM model_rows");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(64, IntegerValue(statement.row()[0]));
  EXPECT_EQ(10, IntegerValue(statement.row()[1]));
  EXPECT_EQ(32, IntegerValue(statement.row()[2]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  ReadStatement grouped =
      PrepareStatement(session, "SELECT (SELECT count() FROM items) FROM model_rows GROUP BY id%3");
  for (std::size_t group = 0; group < 3U; ++group) {
    ASSERT_EQ(ReadStep::Row, TakeValue(grouped.Step()));
    EXPECT_EQ(4, IntegerValue(grouped.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(grouped.Step()));
}

TEST(ReadSession, UsesThePinnedScalarCompoundMetadataExpression) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session, "SELECT (SELECT id FROM items UNION ALL SELECT abs(-9223372036854775808))");
  ASSERT_EQ(1U, statement.result_columns().size());
  EXPECT_EQ(std::nullopt, statement.result_columns()[0].declared_type);
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, DoesNotRequireUnusedScalarUnionComparisonCollations) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(session,
                                             "SELECT (SELECT 1 COLLATE missing UNION SELECT 2),"
                                             "EXISTS(SELECT 1 COLLATE missing UNION SELECT 2)");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, ExecutesTheAcceptedNestedJoinExpressionDepthBoundary) {
  constexpr std::size_t kAcceptedOnTerms = 998;
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  std::string sql = "SELECT (SELECT 1 FROM items a JOIN items b ON 1";
  for (std::size_t term = 1; term < kAcceptedOnTerms; ++term) {
    sql.append(" AND 1");
  }
  sql.push_back(')');
  ReadStatement statement = PrepareStatement(session, sql);
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  sql.insert(sql.size() - 1U, " AND 1");
  const auto rejected = session.Prepare(Utf8View{sql});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
}

TEST(ReadSession, MatchesIndependentScalarAndExistsRangeModelsAcrossRebindings) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  for (const bool reverse : {false, true}) {
    ReadStatement statement = PrepareStatement(
        session, std::string{"SELECT (SELECT id FROM model_rows WHERE id>=?1 ORDER BY id "} +
                     (reverse ? "DESC" : "ASC") +
                     " LIMIT ?2 OFFSET ?3),"
                     "EXISTS(SELECT label FROM model_rows WHERE id>=?1 LIMIT ?2 OFFSET ?3)");
    for (const std::int64_t threshold : {0, 1, 2, 31, 32, 33}) {
      for (const std::int64_t limit : {0, 1, 5, -1}) {
        for (const std::int64_t offset : {-3, 0, 1, 32}) {
          SCOPED_TRACE(::testing::Message{} << reverse << '/' << threshold << '/' << limit << '/'
                                            << offset);
          RequireStatus(statement.Reset());
          RequireStatus(statement.Bind(1, SqlValue::Integer(threshold)));
          RequireStatus(statement.Bind(2, SqlValue::Integer(limit)));
          RequireStatus(statement.Bind(3, SqlValue::Integer(offset)));
          const std::int64_t first = threshold > 1 ? threshold : 1;
          const std::int64_t count = first <= 32 ? 33 - first : 0;
          const std::int64_t skipped = offset > 0 ? offset : 0;
          const bool produces = limit != 0 && skipped < count;
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          if (produces) {
            EXPECT_EQ(reverse ? 32 - skipped : first + skipped, IntegerValue(statement.row()[0]));
          } else {
            EXPECT_EQ(SqlValueType::Null, statement.row()[0].type());
          }
          EXPECT_EQ(produces ? 1 : 0, IntegerValue(statement.row()[1]));
          EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        }
      }
    }
  }
}

TEST(ReadSession, PreservesFullMergedAffinityCollationAndPhysicalSubgroups) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement affinity =
      PrepareStatement(session,
                       "SELECT id='5',coalesce(a.id,b.id)='5',typeof(id) FROM items a "
                       "FULL JOIN model_rows b USING(id) WHERE id=5");
  ASSERT_EQ(ReadStep::Row, TakeValue(affinity.Step()));
  EXPECT_EQ(1, IntegerValue(affinity.row()[0]));
  EXPECT_EQ(0, IntegerValue(affinity.row()[1]));
  EXPECT_EQ("integer", TextValue(affinity.row()[2]));
  EXPECT_EQ(ReadStep::Done, TakeValue(affinity.Step()));
  for (const bool reverse : {false, true}) {
    ReadStatement collation = PrepareStatement(
        session, reverse ? "SELECT count() FROM sqlite_schema a FULL JOIN items b USING(name) "
                           "WHERE name='ALPHA'"
                         : "SELECT count() FROM items a FULL JOIN sqlite_schema b USING(name) "
                           "WHERE name='ALPHA'");
    ASSERT_EQ(ReadStep::Row, TakeValue(collation.Step()));
    EXPECT_EQ(reverse ? 0 : 1, IntegerValue(collation.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(collation.Step()));
  }
  ReadStatement subgroup =
      PrepareStatement(session,
                       "SELECT q.id,c.id FROM items q FULL JOIN items q USING(id) "
                       "FULL JOIN model_rows c USING(id) WHERE id=5");
  EXPECT_EQ("q.id", subgroup.result_columns()[0].name);
  EXPECT_EQ(std::nullopt, subgroup.result_columns()[0].declared_type);
  ASSERT_EQ(ReadStep::Row, TakeValue(subgroup.Step()));
  EXPECT_EQ(SqlValueType::Null, subgroup.row()[0].type());
  EXPECT_EQ(5, IntegerValue(subgroup.row()[1]));
  EXPECT_EQ(ReadStep::Done, TakeValue(subgroup.Step()));
}

TEST(ReadSession, RebindsFullMatchesAndSuppressesDefaultsOnBothMissingSides) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT a.id,b.id,a.text_default,b.text_default,a._rowid_,b._rowid_ "
                       "FROM altered a FULL JOIN altered b ON b.id=a.id+abs(?1) "
                       "ORDER BY b.id IS NULL,b.id LIMIT ?2");
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(-1)));
  for (const auto& expected : std::array{std::array{0, 1}, std::array{1, 2}, std::array{2, 3},
                                         std::array{3, 4}, std::array{4, 0}}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    for (std::size_t side = 0; side < expected.size(); ++side) {
      const int id = expected[side];
      if (id == 0) {
        EXPECT_EQ(SqlValueType::Null, statement.row()[side].type());
        EXPECT_EQ(SqlValueType::Null, statement.row()[side + 4U].type());
      } else {
        EXPECT_EQ(id, IntegerValue(statement.row()[side]));
        EXPECT_EQ(id, IntegerValue(statement.row()[side + 4U]));
      }
      if (id == 1 || id == 2) {
        EXPECT_EQ("fallback", TextValue(statement.row()[side + 2U]));
      } else if (id == 3) {
        EXPECT_EQ("stored", TextValue(statement.row()[side + 2U]));
      } else {
        EXPECT_EQ(SqlValueType::Null, statement.row()[side + 2U].type());
      }
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  RequireStatus(statement.Bind(2, SqlValue::Integer(0)));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(-1)));
  for (std::int64_t id = 1; id <= 4; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    EXPECT_EQ(id, IntegerValue(statement.row()[1]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RebindsExactJoinedRowidKeysWithoutRestrictingFullReplay) {
  struct Case {
    SqlValue key;
    bool matches = false;
  };
  const std::array cases{
      Case{.key = SqlValue::Integer(2), .matches = true},
      Case{.key = SqlValue::Real(2.0), .matches = true},
      Case{.key = SqlValue::Text("02"), .matches = true},
      Case{.key = SqlValue::Text("2.0"), .matches = true},
      Case{.key = SqlValue::Text("2e0"), .matches = true},
      Case{.key = SqlValue::Real(2.5)},
      Case{.key = SqlValue::Text("2x")},
      Case{.key = SqlValue{}},
      Case{.key = SqlValue::Integer(std::numeric_limits<std::int64_t>::min())},
      Case{.key = SqlValue::Integer(std::numeric_limits<std::int64_t>::max())},
      Case{.key = SqlValue::Integer(1), .matches = true},
  };
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session, "SELECT count(),count(a.id),count(b.id) FROM items a FULL JOIN items b ON b.id=?1");
  for (const Case& test_case : cases) {
    RequireStatus(statement.Bind(1, test_case.key));
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test_case.matches ? 7 : 8, IntegerValue(statement.row()[0]));
    EXPECT_EQ(4, IntegerValue(statement.row()[1]));
    EXPECT_EQ(test_case.matches ? 7 : 4, IntegerValue(statement.row()[2]));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
}

TEST(ReadSession, RebindsComputedJoinedRowidKeysAcrossPreservedSources) {
  constexpr std::array<std::byte, 1> kNumericBlob{std::byte{0x31}};
  struct Case {
    SqlValue offset;
    std::int64_t matches = 0;
  };
  const std::array cases{
      Case{.offset = SqlValue::Integer(0), .matches = 4},
      Case{.offset = SqlValue::Integer(1), .matches = 3},
      Case{.offset = SqlValue::Integer(-1), .matches = 3},
      Case{.offset = SqlValue::Real(1.0), .matches = 3},
      Case{.offset = SqlValue::Real(0.5)},
      Case{.offset = SqlValue{}},
      Case{.offset = SqlValue::Text("1x"), .matches = 3},
      Case{.offset = SqlValue::Text("bad"), .matches = 4},
      Case{.offset = SqlValue::Blob(ByteBuffer::CopyOf(kNumericBlob)), .matches = 3},
      Case{.offset = SqlValue::Integer(std::numeric_limits<std::int64_t>::max())},
      Case{.offset = SqlValue::Integer(std::numeric_limits<std::int64_t>::min())},
      Case{.offset = SqlValue::Real(std::numeric_limits<double>::infinity())},
  };
  for (const bool file_backed : {false, true}) {
    const ReadSessionOptions options{
        .temporary_storage =
            TemporaryStorageOptions{
                .mode = file_backed ? TemporaryStoreMode::File : TemporaryStoreMode::Memory,
                .sorter_memory_threshold = ByteCount{32U * 1024U},
            },
    };
    for (const std::string_view join : {"JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
      SCOPED_TRACE(::testing::Message() << file_backed << " " << join);
      auto session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string(), options));
      auto statement =
          PrepareStatement(session, "SELECT count(),count(a.id),count(b.id) FROM items a " +
                                        std::string{join} + " items b ON b.id=a.id+?1");
      for (const auto& test_case : cases) {
        RequireStatus(statement.Bind(1, test_case.offset));
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        const auto matches = test_case.matches;
        const auto rows = join == "JOIN" ? matches : join == "FULL JOIN" ? 8 - matches : 4;
        EXPECT_EQ(rows, IntegerValue(statement.row()[0]));
        EXPECT_EQ(join == "JOIN" || join == "RIGHT JOIN" ? matches : 4,
                  IntegerValue(statement.row()[1]));
        EXPECT_EQ(join == "JOIN" || join == "LEFT JOIN" ? matches : 4,
                  IntegerValue(statement.row()[2]));
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        RequireStatus(statement.Reset());
      }
    }
  }
}

TEST(ReadSession, ResetsRightReplayAndKeepsNullPrefixDefaultsOutOfOutput) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT id,a.id,a.text_default,b.id FROM altered a "
                       "RIGHT JOIN model_rows b USING(id) WHERE id<=?1 ORDER BY id LIMIT ?2");
  RequireStatus(statement.Bind(1, SqlValue::Integer(5)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(-1)));
  for (std::int64_t id = 1; id <= 5; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    EXPECT_EQ(id, IntegerValue(statement.row()[3]));
    if (id <= 2) {
      EXPECT_EQ("fallback", TextValue(statement.row()[2]));
    } else if (id == 3) {
      EXPECT_EQ("stored", TextValue(statement.row()[2]));
    } else {
      EXPECT_EQ(SqlValueType::Null, statement.row()[2].type());
    }
    if (id == 5) {
      EXPECT_EQ(SqlValueType::Null, statement.row()[1].type());
    } else {
      EXPECT_EQ(id, IntegerValue(statement.row()[1]));
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(32)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(2, SqlValue::Integer(0)));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, CleansAndRecoversRightMatchRelationsAfterTemporaryWriteFailure) {
  ExercisePreservedRightMatchFailure(
      "SELECT count(),count(a.rowid) FROM sqlite_schema a RIGHT JOIN items b ON a.name='items'",
      4096);
}

TEST(ReadSession, CleansAndRecoversFullMatchRelationsAfterTemporaryWriteFailure) {
  ExercisePreservedRightMatchFailure(
      "SELECT count(),count(a.rowid) FROM sqlite_schema a FULL JOIN items b ON a.name='items'",
      4100);
}

TEST(ReadSession, CleansAndRecoversParameterizedMatchRelationsAfterTemporaryWriteFailure) {
  ExercisePreservedRightMatchFailure(
      "SELECT count(),count(a.rowid) FROM items a FULL JOIN items b ON b.id=a.id", 4096);
}

TEST(ReadSession, CleansAndRecoversIndexedMatchRelationsAfterTemporaryWriteFailure) {
  ExercisePreservedRightMatchFailure(
      "SELECT count(),count(a.rowid) FROM items a FULL JOIN items b ON b.category=a.category",
      4096);
}

TEST(ReadSession, CleansAndRecoversNoncoveringIndexedMatchRelationsAfterTemporaryWriteFailure) {
  ExercisePreservedRightMatchFailure(
      "SELECT count(b.payload),count(a.rowid) FROM items a FULL JOIN items b "
      "ON b.category=a.category",
      4096);
}

TEST(ReadSession, CleansAndRecoversRangeMatchRelationsAfterTemporaryWriteFailure) {
  ExercisePreservedRightMatchFailure(
      "SELECT count(),count(a.rowid) FROM items a FULL JOIN items b "
      "ON b.category>=a.category AND b.category<=a.category",
      4096);
}

TEST(ReadSession, CleansAndRecoversNoncoveringRangeMatchRelationsAfterTemporaryWriteFailure) {
  ExercisePreservedRightMatchFailure(
      "SELECT count(b.payload),count(a.rowid) FROM items a FULL JOIN items b "
      "ON b.category>=a.category AND b.category<=a.category",
      4096);
}

TEST(ReadSession, PreservesBothFullSidesAcrossExternalOrderAndPmaFailureRecovery) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<int>(mode));
    const auto state = std::make_shared<TemporaryFileState>();
    const ReadSessionOptions options{
        .temporary_storage =
            TemporaryStorageOptions{
                .mode = mode,
                .sorter_memory_threshold =
                    ByteCount{mode == TemporaryStoreMode::File ? 32U << 10U : 1U << 20U},
            },
    };
    ReadSession session =
        TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                    ReadCompatibilityFixturePath().string(), options));
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT coalesce(a.id,b.id) FROM model_rows a FULL JOIN model_rows b ON 0 "
                         "CROSS JOIN model_rows c ORDER BY 1 DESC,a.id,b.id,c.id");
    if (mode == TemporaryStoreMode::File) {
      state->writes_until_failure = 0U;
      const auto failed = statement.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Io, failed.error().code());
      EXPECT_GT(state->open_count, 0U);
      EXPECT_EQ(0U, state->live_count);
      const auto reset = statement.Reset();
      ASSERT_FALSE(reset.has_value());
      EXPECT_EQ(ErrorCode::Io, reset.error().code());
    }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    instrumentation::ProbeCounterCollection work{
        instrumentation::ProbeCollectionKind::AggregateWork};
    const instrumentation::ScopedProbeCounterCollection scope{work};
#endif
    for (std::size_t row = 0; row < 2048U; ++row) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(static_cast<std::int64_t>(32U - row / 64U), IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(0U, state->live_count);
    EXPECT_LE(state->peak_live_count, 3U);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    EXPECT_EQ(mode == TemporaryStoreMode::File,
              work.Value(instrumentation::AggregateWorkMetric::SorterSpillWrites) > 0U);
#endif
    RequireStatus(statement.Reset());
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    RequireStatus(statement.Finalize());
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, PreservesRightMatchedSetsAcrossMemoryAndGenuineExternalOrderSpill) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<int>(mode));
    const auto state = std::make_shared<TemporaryFileState>();
    const ReadSessionOptions options{
        .temporary_storage =
            TemporaryStorageOptions{
                .mode = mode,
                .sorter_memory_threshold =
                    ByteCount{mode == TemporaryStoreMode::File ? 64U << 10U : 1U << 20U},
            },
    };
    ReadSession session =
        TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                    ReadCompatibilityFixturePath().string(), options));
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT b.id FROM model_rows a RIGHT JOIN model_rows b ON 1 "
                         "CROSS JOIN model_rows c WHERE (a.id<=8 OR a.id IS NULL) "
                         "ORDER BY b.id DESC,a.id,c.id");
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    instrumentation::ProbeCounterCollection work{
        instrumentation::ProbeCollectionKind::AggregateWork};
    const instrumentation::ScopedProbeCounterCollection scope{work};
#endif
    for (std::size_t row = 0; row < 8192U; ++row) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(static_cast<std::int64_t>(32U - row / 256U), IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(mode == TemporaryStoreMode::File, state->open_count > 0U);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
    EXPECT_EQ(mode == TemporaryStoreMode::File,
              work.Value(instrumentation::AggregateWorkMetric::SorterSpillWrites) > 0U);
#endif
    EXPECT_LE(state->peak_live_count, 3U);
    EXPECT_EQ(0U, state->live_count);
    RequireStatus(statement.Reset());
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    RequireStatus(statement.Finalize());
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, RebindsMergedGroupingAcrossEarlyAndZeroLimits) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT id,count(b.id),min(b.text_default) "
                       "FROM model_rows a LEFT JOIN altered b USING(id) WHERE id<=?1 "
                       "GROUP BY id ORDER BY id LIMIT ?2");
  RequireStatus(statement.Bind(1, SqlValue::Integer(5)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(-1)));
  for (std::int64_t id = 1; id <= 5; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    EXPECT_EQ(id <= 4 ? 1 : 0, IntegerValue(statement.row()[1]));
    if (id <= 2) {
      EXPECT_EQ("fallback", TextValue(statement.row()[2]));
    } else if (id == 3) {
      EXPECT_EQ("stored", TextValue(statement.row()[2]));
    } else {
      EXPECT_EQ(SqlValueType::Null, statement.row()[2].type());
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(32)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[0]));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Text("not reached")));
  RequireStatus(statement.Bind(2, SqlValue::Integer(0)));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, ExecutesOwnedCommaAndCrossJoinRowsWithResetAndLimit) {
  ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
  const std::array queries{
      "SELECT a.id,b.id FROM Items a,Items b "
      "WHERE a.id<=2 AND b.id<=2 ORDER BY a.id,b.id LIMIT ?1 OFFSET ?2",
      "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
      "WHERE a.id<=2 AND b.id<=2 ORDER BY a.id,b.id LIMIT ?1 OFFSET ?2",
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    ReadStatement statement = PrepareStatement(session, sql);
    RequireStatus(statement.Bind(1, SqlValue::Integer(2)));
    RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
    for (const auto& expected : std::array{std::array{1, 2}, std::array{2, 1}}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      ASSERT_EQ(2U, statement.row().size());
      EXPECT_EQ(expected[0], IntegerValue(statement.row()[0]));
      EXPECT_EQ(expected[1], IntegerValue(statement.row()[1]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
    RequireStatus(statement.Bind(2, SqlValue::Text("not evaluated")));
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, RebindsLeftMatchesAndSuppressesDefaultsOnlyForNullExtension) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT a.id,b.id,b.text_default,b.real_default,b.integer_default,b._rowid_ "
                       "FROM Items a LEFT JOIN altered b ON b.id=a.id+abs(?1) "
                       "ORDER BY a.id LIMIT ?2");
  RequireStatus(statement.Bind(1, SqlValue::Integer(1)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(-1)));
  for (std::int64_t id = 1; id <= 4; ++id) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    if (id == 1) {
      EXPECT_EQ(2, IntegerValue(statement.row()[1]));
      EXPECT_EQ("fallback", TextValue(statement.row()[2]));
      EXPECT_EQ(1.25, statement.row()[3].real_value());
      EXPECT_EQ(7, IntegerValue(statement.row()[4]));
      EXPECT_EQ(2, IntegerValue(statement.row()[5]));
    } else if (id == 2) {
      EXPECT_EQ(3, IntegerValue(statement.row()[1]));
      EXPECT_EQ("stored", TextValue(statement.row()[2]));
    } else {
      for (std::size_t column = id == 3 ? 2U : 1U; column < 5U; ++column) {
        EXPECT_EQ(SqlValueType::Null, statement.row()[column].type());
      }
      if (id == 3) {
        EXPECT_EQ(4, IntegerValue(statement.row()[1]));
        EXPECT_EQ(4, IntegerValue(statement.row()[5]));
      } else {
        EXPECT_EQ(SqlValueType::Null, statement.row()[5].type());
      }
    }
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
  RequireStatus(statement.Bind(2, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(1, IntegerValue(statement.row()[1]));
  EXPECT_EQ("fallback", TextValue(statement.row()[2]));
  RequireStatus(statement.Reset());
  RequireStatus(statement.Bind(1, SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  RequireStatus(statement.Bind(2, SqlValue::Integer(0)));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, RecoversJoinedCursorReadFailureAndCleansOwnedState) {
  struct Case {
    std::string_view sql;
    std::int64_t first;
    std::optional<std::int64_t> second{};
  };
  const std::array cases{
      Case{.sql = "SELECT a.id,b.id FROM Items a CROSS JOIN storage_values b LIMIT 1",
           .first = 1,
           .second = 1},
      Case{.sql = "SELECT count() FROM Items a CROSS JOIN storage_values b", .first = 44},
      Case{.sql = "SELECT b.id,count() FROM Items a CROSS JOIN storage_values b "
                  "GROUP BY b.id ORDER BY b.id LIMIT 1",
           .first = 1,
           .second = 4},
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN storage_values b ON b.id=a.id LIMIT 1",
           .first = 1,
           .second = 1},
      Case{.sql = "SELECT count(b.id) FROM Items a LEFT JOIN storage_values b ON b.id=a.id+99",
           .first = 0},
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN storage_values b USING(id) LIMIT 1",
           .first = 1,
           .second = 1},
      Case{.sql = "SELECT count(b.id) FROM Items a LEFT JOIN storage_values b USING(id)",
           .first = 4},
      Case{.sql = "SELECT a.id,b.id FROM Items a RIGHT JOIN storage_values b ON a.id=b.id LIMIT 1",
           .first = 1,
           .second = 1},
      Case{.sql = "SELECT count() FROM Items a RIGHT JOIN storage_values b ON a.id=b.id",
           .first = 11},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN storage_values b ON a.id=b.id LIMIT 1",
           .first = 1,
           .second = 1},
      Case{.sql = "SELECT count() FROM Items a FULL JOIN storage_values b ON 0", .first = 15},
      Case{.sql = "SELECT count() FROM Items a FULL JOIN storage_values b USING(id)", .first = 11},
      Case{.sql = "SELECT a.*,a.id,b.id FROM Items a FULL JOIN storage_values b USING(id) "
                  "WHERE b.id=11 LIMIT 1",
           .first = 11},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto state = std::make_shared<TemporaryFileState>();
    auto vfs = std::make_unique<TemporaryTrackingVfs>(state);
    ReadSession session =
        TakeValue(ReadSession::Open(std::move(vfs), ReadCompatibilityFixturePath().string()));
    ReadStatement statement = PrepareStatement(session, test_case.sql);
    state->main_read_failure_offset = FileOffset{1024};
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(1U, state->main_read_failures);
    EXPECT_EQ(0U, state->live_count);
    const auto reset = statement.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(ErrorCode::Io, reset.error().code());
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(test_case.first, IntegerValue(statement.row()[0]));
    if (test_case.second.has_value()) {
      EXPECT_EQ(*test_case.second, IntegerValue(statement.row()[1]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Finalize());
  }
}

TEST(ReadSession, ExecutesJoinDestinationsInMemoryAndFileModes) {
  struct JoinCase {
    std::string_view sql;
    std::size_t rows;
    bool descending;
    std::size_t copies = 1;
    bool exercise_write_failure = false;
  };
  const std::string wildcard_sql =
      "SELECT a.*,b.id,'" + std::string(2048, 'x') +
      "' FROM items a RIGHT JOIN model_rows b USING(id) ORDER BY 1 DESC,b.id";
  const std::array cases{
      JoinCase{.sql = "SELECT b.id FROM model_rows a CROSS JOIN model_rows b "
                      "ORDER BY b.id DESC,a.id",
               .rows = 1024,
               .descending = true,
               .copies = 32},
      JoinCase{.sql = "SELECT DISTINCT b.id FROM model_rows a CROSS JOIN model_rows b "
                      "WHERE a.id<=2 ORDER BY 1 DESC",
               .rows = 32,
               .descending = true},
      JoinCase{.sql = "SELECT b.id FROM model_rows a CROSS JOIN model_rows b WHERE a.id=1 "
                      "UNION SELECT 99 ORDER BY 1",
               .rows = 33,
               .descending = false},
      JoinCase{.sql = "SELECT b.id FROM model_rows a CROSS JOIN model_rows b "
                      "GROUP BY b.id HAVING count()>1 ORDER BY b.id DESC",
               .rows = 32,
               .descending = true},
      JoinCase{.sql = "SELECT a.id FROM model_rows a LEFT JOIN items b USING(id) "
                      "CROSS JOIN model_rows c ORDER BY a.id+0 DESC,c.id",
               .rows = 1024,
               .descending = true,
               .copies = 32},
      JoinCase{.sql = "SELECT id FROM model_rows a NATURAL LEFT JOIN model_rows b ORDER BY id DESC",
               .rows = 32,
               .descending = true},
      JoinCase{.sql = wildcard_sql, .rows = 32, .descending = true, .exercise_write_failure = true},
  };
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<int>(mode));
    const auto state = std::make_shared<TemporaryFileState>();
    auto vfs = std::make_unique<TemporaryTrackingVfs>(state);
    const ReadSessionOptions options{
        .temporary_storage =
            TemporaryStorageOptions{
                .mode = mode,
                .sorter_memory_threshold =
                    ByteCount{mode == TemporaryStoreMode::File ? 32U << 10U : 1U << 20U},
            },
    };
    ReadSession session = TakeValue(
        ReadSession::Open(std::move(vfs), ReadCompatibilityFixturePath().string(), options));
    for (const JoinCase& test_case : cases) {
      SCOPED_TRACE(test_case.sql);
      const std::size_t opens_before = state->open_count;
      ReadStatement statement = PrepareStatement(session, test_case.sql);
      if (mode == TemporaryStoreMode::File && test_case.exercise_write_failure) {
        state->writes_until_failure = 0U;
        const auto failed = statement.Step();
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(ErrorCode::Io, failed.error().code());
        EXPECT_GT(state->open_count, opens_before);
        EXPECT_EQ(0U, state->live_count);
        const auto reset = statement.Reset();
        ASSERT_FALSE(reset.has_value());
        EXPECT_EQ(ErrorCode::Io, reset.error().code());
      }
      std::size_t rows = 0;
      while (true) {
        const auto stepped = statement.Step();
        ASSERT_TRUE(stepped.has_value()) << stepped.error().ToString();
        if (*stepped == ReadStep::Done) {
          break;
        }
        ASSERT_TRUE(statement.row()[0].integer_value().has_value());
        const auto expected =
            static_cast<std::int64_t>(test_case.descending ? 32U - rows / test_case.copies
                                      : rows == 32U        ? 99U
                                                           : rows + 1U);
        EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
        ++rows;
      }
      EXPECT_EQ(test_case.rows, rows);
      if (mode == TemporaryStoreMode::File && test_case.copies > 1U) {
        EXPECT_GT(state->open_count, opens_before);
      }
      EXPECT_EQ(0U, state->live_count);
      EXPECT_LE(state->peak_live_count, 2U);
      RequireStatus(statement.Reset());
      EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      RequireStatus(statement.Finalize());
      EXPECT_EQ(0U, state->live_count);
    }
    EXPECT_EQ(mode == TemporaryStoreMode::File, state->open_count > 0U);
  }
}

TEST(ReadSession, StreamsJoinedCompoundsWithinTheExistingWorkingSetWithoutLeakingFiles) {
  constexpr std::size_t kSorterWorkingSetBytes = 1024;
  const auto state = std::make_shared<TemporaryFileState>();
  auto vfs = std::make_unique<TemporaryTrackingVfs>(state);
  const ReadSessionOptions options{
      .temporary_storage =
          TemporaryStorageOptions{
              .mode = TemporaryStoreMode::File,
              .sorter_memory_threshold = ByteCount{kSorterWorkingSetBytes},
          },
  };
  ReadSession session = TakeValue(
      ReadSession::Open(std::move(vfs), ReadCompatibilityFixturePath().string(), options));
  ReadStatement streaming =
      PrepareStatement(session,
                       "SELECT b.id FROM model_rows a CROSS JOIN model_rows b WHERE a.id=1 "
                       "UNION SELECT 99 ORDER BY 1");
  for (std::int64_t expected = 1; expected <= 32; ++expected) {
    ASSERT_EQ(ReadStep::Row, TakeValue(streaming.Step()));
    EXPECT_EQ(expected, IntegerValue(streaming.row()[0]));
  }
  ASSERT_EQ(ReadStep::Row, TakeValue(streaming.Step()));
  EXPECT_EQ(99, IntegerValue(streaming.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(streaming.Step()));
  EXPECT_EQ(0U, state->open_count);
  RequireStatus(streaming.Reset());
  EXPECT_EQ(ReadStep::Row, TakeValue(streaming.Step()));
  EXPECT_EQ(1, IntegerValue(streaming.row()[0]));
  RequireStatus(streaming.Finalize());
  EXPECT_EQ(0U, state->live_count);
}

TEST(ReadSession, GroupsPhysicalAndNullExtendedRowsThroughSharedSpillStorage) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<int>(mode));
    const auto state = std::make_shared<TemporaryFileState>();
    const ReadSessionOptions options{
        .temporary_storage =
            TemporaryStorageOptions{
                .mode = mode,
                .sorter_memory_threshold =
                    ByteCount{mode == TemporaryStoreMode::File ? 32U << 10U : 1U << 20U},
            },
    };
    ReadSession session =
        TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                    ReadCompatibilityFixturePath().string(), options));
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT a.id,count(),count(b.id),group_concat(b.id ORDER BY b.id DESC) "
                         "FROM model_rows a LEFT JOIN model_rows b ON a.id<32 "
                         "GROUP BY a.id ORDER BY a.id");
    std::string expected_ids;
    for (std::int64_t id = 32; id > 0; --id) {
      if (!expected_ids.empty()) {
        expected_ids += ',';
      }
      expected_ids += std::to_string(id);
    }
    for (std::int64_t id = 1; id <= 32; ++id) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(id, IntegerValue(statement.row()[0]));
      EXPECT_EQ(id == 32 ? 1 : 32, IntegerValue(statement.row()[1]));
      EXPECT_EQ(id == 32 ? 0 : 32, IntegerValue(statement.row()[2]));
      if (id == 32) {
        EXPECT_EQ(SqlValueType::Null, statement.row()[3].type());
      } else {
        EXPECT_EQ(expected_ids, TextValue(statement.row()[3]));
      }
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(mode == TemporaryStoreMode::File, state->open_count > 0U);
    EXPECT_LE(state->peak_live_count, 2U);
    EXPECT_EQ(0U, state->live_count);
    RequireStatus(statement.Reset());
    EXPECT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    RequireStatus(statement.Finalize());
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, BypassesAllSixtyFourSourcesForZeroLimit) {
  struct Case {
    std::string_view operation;
    std::string_view condition;
  };
  const std::array cases{
      Case{.operation = " CROSS JOIN Items AS t", .condition = ""},
      Case{.operation = " LEFT JOIN Items AS t", .condition = " ON 0"},
      Case{.operation = " LEFT JOIN Items AS t", .condition = " USING(id)"},
      Case{.operation = " NATURAL LEFT JOIN Items AS t", .condition = ""},
      Case{.operation = " RIGHT JOIN Items AS t", .condition = " ON 0"},
      Case{.operation = " RIGHT JOIN Items AS t", .condition = " USING(id)"},
      Case{.operation = " NATURAL RIGHT JOIN Items AS t", .condition = ""},
      Case{.operation = " FULL JOIN Items AS t", .condition = " ON 0"},
      Case{.operation = " FULL JOIN Items AS t", .condition = " USING(id)"},
      Case{.operation = " NATURAL FULL JOIN Items AS t", .condition = ""},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.operation);
    SCOPED_TRACE(test_case.condition);
    ReadSession session = TakeValue(ReadSession::Open(FixturePath().string()));
    std::string sql = "SELECT 1 FROM Items AS t0";
    for (std::size_t index = 1; index < kMaximumSelectSources; ++index) {
      sql += std::string{test_case.operation} + std::to_string(index) +
             std::string{test_case.condition};
    }
    sql += " LIMIT 0";
    ReadStatement statement = PrepareStatement(session, sql);
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  }
}

TEST(ReadSession, StopsInputOrderedRowsBeforeLaterPredicateError) {
  ReadSession session = TakeValue(ReadSession::Open(ReadCompatibilityFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT id FROM items "
                       "WHERE id<=4 AND iif(id=4,abs(-9223372036854775808),1) ORDER BY id LIMIT 2");
  for (const std::int64_t expected : {1, 2}) {
    ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
    EXPECT_EQ(expected, IntegerValue(statement.row()[0]));
  }
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, StreamsNonDefaultNullOrderBeforeSkippedPartitionErrors) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement statement =
      PrepareStatement(session,
                       "SELECT id FROM key_rows "
                       "WHERE iif(numeric_key IS NULL,abs(-9223372036854775808),1) "
                       "ORDER BY numeric_key NULLS LAST LIMIT 1");
  ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
  EXPECT_EQ(3, IntegerValue(statement.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
}

TEST(ReadSession, ResetsBothNullPartitionsWithoutOpeningTemporaryFiles) {
  struct Case {
    std::string_view sql;
    std::vector<std::int64_t> ids;
  };
  const std::array cases{
      Case{"SELECT id FROM key_rows ORDER BY numeric_key NULLS LAST",
           {3, 2, 1, 4, 5, 7, 9, 11, 10, 8, 6, 12}},
      Case{"SELECT id,payload FROM key_rows ORDER BY numeric_key DESC NULLS FIRST",
           {12, 6, 8, 10, 11, 9, 7, 5, 4, 1, 2, 3}},
      Case{"SELECT id FROM key_rows WHERE default_text='fallback' "
           "ORDER BY numeric_key NULLS LAST LIMIT 4 OFFSET 8",
           {11, 6, 8, 12}},
      Case{"SELECT id FROM key_rows WHERE text_key='alpha' "
           "ORDER BY numeric_key DESC NULLS FIRST",
           {5, 4}},
      Case{"SELECT id FROM key_rows WHERE text_key='missing' ORDER BY numeric_key NULLS LAST", {}},
  };
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    const auto state = std::make_shared<TemporaryFileState>();
    const ReadSessionOptions options{
        .temporary_storage = TemporaryStorageOptions{.mode = mode},
    };
    ReadSession session = TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                                      JoinedIndexFixturePath().string(), options));
    for (const Case& test : cases) {
      SCOPED_TRACE(test.sql);
      ReadStatement statement = PrepareStatement(session, test.sql);
      if (!test.ids.empty()) {
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        EXPECT_EQ(test.ids.front(), IntegerValue(statement.row()[0]));
        RequireStatus(statement.Reset());
      }
      for (int execution = 0; execution < 2; ++execution) {
        for (const std::int64_t id : test.ids) {
          ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
          EXPECT_EQ(id, IntegerValue(statement.row()[0]));
        }
        EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
        RequireStatus(statement.Reset());
      }
      RequireStatus(statement.Finalize());
    }
    EXPECT_EQ(0U, state->open_count);
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, RebindsNullOrderEqualityPrefixesAndRetainsLaterErrors) {
  struct Case {
    std::string_view prefix;
    std::vector<std::int64_t> ids;
  };
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement statement = PrepareStatement(
      session, "SELECT id,payload FROM key_rows WHERE text_key=?1 ORDER BY numeric_key NULLS LAST");
  for (const Case& test :
       {Case{"beta", {9, 8}}, Case{"ALPHA", {4, 5}}, Case{"missing", {}}, Case{"1", {1}}}) {
    SCOPED_TRACE(test.prefix);
    RequireStatus(statement.Bind(1, SqlValue::Text(std::string{test.prefix})));
    for (const std::int64_t id : test.ids) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Reset());
  }
  RequireStatus(statement.Bind(1, SqlValue{}));
  EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
  RequireStatus(statement.Finalize());

  ReadStatement error = PrepareStatement(session,
                                         "SELECT id FROM key_rows WHERE text_key='beta' "
                                         "AND iif(numeric_key IS NULL,abs(-9223372036854775808),1) "
                                         "ORDER BY numeric_key NULLS LAST LIMIT 2");
  ASSERT_EQ(ReadStep::Row, TakeValue(error.Step()));
  EXPECT_EQ(9, IntegerValue(error.row()[0]));
  const auto failed = error.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_NE(std::string_view::npos, failed.error().message().find("integer overflow"));
}

TEST(ReadSession, ReusesTwoPassNullOrderingInScalarJoinedAndCompoundProducers) {
  struct Case {
    std::string_view sql;
    std::vector<std::int64_t> ids;
  };
  const std::array cases{
      Case{"SELECT (SELECT id FROM key_rows "
           "WHERE iif(numeric_key IS NULL,abs(-9223372036854775808),1) "
           "ORDER BY numeric_key NULLS LAST LIMIT 1)",
           {3}},
      Case{"SELECT b.id FROM probe_rows a CROSS JOIN key_rows b "
           "WHERE a.id=1 AND iif(b.numeric_key IS NULL,abs(-9223372036854775808),1) "
           "ORDER BY b.numeric_key NULLS LAST LIMIT 1",
           {3}},
      Case{"SELECT id,numeric_key FROM key_rows UNION ALL SELECT 100,0 "
           "ORDER BY 2 NULLS LAST LIMIT 2",
           {100, 3}},
      Case{"SELECT id FROM key_rows "
           "WHERE iif(numeric_key IS NOT NULL,abs(-9223372036854775808),1) "
           "ORDER BY numeric_key DESC NULLS FIRST LIMIT 1",
           {12}},
      Case{"SELECT id FROM key_rows "
           "WHERE iif(text_key IS NULL,abs(-9223372036854775808),1) "
           "ORDER BY text_key COLLATE BINARY NULLS LAST LIMIT 1",
           {3}},
      Case{"SELECT b.id FROM probe_rows a RIGHT JOIN key_rows b "
           "ON b.default_text=a.text_key AND a.id=5 "
           "ORDER BY b.numeric_key NULLS LAST,b.id",
           {1, 2, 3, 4, 5, 7, 9, 10, 11, 6, 8, 12}},
  };
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    ReadStatement statement = PrepareStatement(session, test.sql);
    for (int execution = 0; execution < 2; ++execution) {
      for (const std::int64_t id : test.ids) {
        ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
        EXPECT_EQ(id, IntegerValue(statement.row()[0]));
      }
      EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
      RequireStatus(statement.Reset());
    }
    RequireStatus(statement.Finalize());
  }
}

TEST(ReadSession, ReusesNullPassStateAcrossVirtualRowsAndCapturedKeys) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  ReadStatement joined = PrepareStatement(session,
                                          "SELECT b.id FROM probe_rows a LEFT JOIN key_rows b "
                                          "ON b.default_text=a.text_key WHERE a.id=?1 "
                                          "ORDER BY b.numeric_key NULLS LAST");
  ReadStatement scalar = PrepareStatement(
      session,
      "SELECT (SELECT b.id FROM key_rows b WHERE b.default_text=a.text_key "
      "ORDER BY b.numeric_key NULLS LAST LIMIT 1) FROM probe_rows a WHERE a.id=?1");
  for (const std::int64_t probe : {6, 5, 3, 6}) {
    SCOPED_TRACE(probe);
    RequireStatus(joined.Bind(1, SqlValue::Integer(probe)));
    RequireStatus(scalar.Bind(1, SqlValue::Integer(probe)));
    if (probe == 6) {
      for (const std::int64_t id : {1, 2, 3, 4, 5, 7, 9, 10, 11, 6, 8, 12}) {
        ASSERT_EQ(ReadStep::Row, TakeValue(joined.Step()));
        EXPECT_EQ(id, IntegerValue(joined.row()[0]));
      }
      ASSERT_EQ(ReadStep::Row, TakeValue(scalar.Step()));
      EXPECT_EQ(1, IntegerValue(scalar.row()[0]));
    } else {
      ASSERT_EQ(ReadStep::Row, TakeValue(joined.Step()));
      EXPECT_EQ(SqlValueType::Null, joined.row()[0].type());
      ASSERT_EQ(ReadStep::Row, TakeValue(scalar.Step()));
      EXPECT_EQ(SqlValueType::Null, scalar.row()[0].type());
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(joined.Step()));
    EXPECT_EQ(ReadStep::Done, TakeValue(scalar.Step()));
    RequireStatus(joined.Reset());
    RequireStatus(scalar.Reset());
  }
}

TEST(ReadSession, RecoversEitherTwoPassNullOrderCursorAfterAReadFailure) {
  constexpr std::uint64_t kFixturePageBytes = 512;
  for (const std::string_view object : {"keys_default_num", "key_rows"}) {
    SCOPED_TRACE(object);
    const auto state = std::make_shared<TemporaryFileState>();
    ReadSession session = TakeValue(ReadSession::Open(std::make_unique<TemporaryTrackingVfs>(state),
                                                      JoinedIndexFixturePath().string()));
    ReadStatement root = PrepareStatement(
        session, "SELECT rootpage FROM sqlite_schema WHERE name='" + std::string{object} + "'");
    ASSERT_EQ(ReadStep::Row, TakeValue(root.Step()));
    const auto page = IntegerValue(root.row()[0]);
    ASSERT_GT(page, 0);
    RequireStatus(root.Finalize());
    ReadStatement statement =
        PrepareStatement(session,
                         "SELECT id,payload FROM key_rows WHERE default_text='fallback' "
                         "ORDER BY numeric_key NULLS LAST LIMIT ?1");
    RequireStatus(statement.Bind(1, SqlValue::Integer(0)));
    state->main_read_failure_offset =
        FileOffset{(static_cast<std::uint64_t>(page) - 1U) * kFixturePageBytes};
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    EXPECT_EQ(0U, state->main_read_failures);
    RequireStatus(statement.Reset());
    RequireStatus(statement.Bind(1, SqlValue::Integer(2)));
    const auto failed = statement.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(1U, state->main_read_failures);
    const auto reset = statement.Reset();
    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(ErrorCode::Io, reset.error().code());
    for (const std::int64_t id : {1, 2}) {
      ASSERT_EQ(ReadStep::Row, TakeValue(statement.Step()));
      EXPECT_EQ(id, IntegerValue(statement.row()[0]));
    }
    EXPECT_EQ(ReadStep::Done, TakeValue(statement.Step()));
    RequireStatus(statement.Finalize());
    EXPECT_EQ(0U, state->open_count);
    EXPECT_EQ(0U, state->live_count);
  }
}

TEST(ReadSession, RecyclingPrepareFinalizeDestructorAndDeepParenthesizedExecution) {
  ReadSession session = TakeValue(ReadSession::Open(JoinedIndexFixturePath().string()));
  // Repeated Prepare + Finalize exercises full recycled compiler/VM/statement storage.
  for (int i = 0; i < 12; ++i) {
    ReadStatement stmt =
        PrepareStatement(session, "SELECT id FROM key_rows WHERE id=?1 ORDER BY id LIMIT 1");
    RequireStatus(stmt.Bind(1, SqlValue::Integer(1)));
    ASSERT_EQ(ReadStep::Row, TakeValue(stmt.Step()));
    EXPECT_EQ(1, IntegerValue(stmt.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(stmt.Step()));
    if (i % 2 == 0) {
      RequireStatus(stmt.Finalize());
      // Second Finalize after recycling must remain a harmless no-op.
      RequireStatus(stmt.Finalize());
    }
    // Odd iterations exercise ~ReadStatement() recycling without explicit Finalize().
  }

  // Non-SELECT and EXPLAIN reject cleanly and return recycled SyntaxTree storage.
  EXPECT_FALSE(session.Prepare(Utf8View{"CREATE TABLE t(x INT)"}).has_value());
  EXPECT_FALSE(session.Prepare(Utf8View{"EXPLAIN SELECT 1"}).has_value());
  const auto empty = TakeValue(session.Prepare(Utf8View{"   ;  "}));
  EXPECT_FALSE(empty.statement.has_value());

  // 256-deep nested parenthesized column executes accurately through Bind/Height unwrapping.
  std::string deep = "SELECT ";
  deep.append(256U, '(');
  deep += "id";
  deep.append(256U, ')');
  deep += " FROM key_rows WHERE id=?1";
  ReadStatement deep_stmt = PrepareStatement(session, deep);
  RequireStatus(deep_stmt.Bind(1, SqlValue::Integer(2)));
  ASSERT_EQ(ReadStep::Row, TakeValue(deep_stmt.Step()));
  EXPECT_EQ(2, IntegerValue(deep_stmt.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(deep_stmt.Step()));
  RequireStatus(deep_stmt.Finalize());

  // Finalized statement preserves finalized diagnostic text even after recycling into pool.
  const auto step_after_fin = deep_stmt.Step();
  ASSERT_FALSE(step_after_fin.has_value());
  EXPECT_EQ(ErrorCode::Misuse, step_after_fin.error().code());
  EXPECT_NE(std::string_view{step_after_fin.error().message()}.find("finalized"),
            std::string_view::npos);
  const auto reset_after_fin = deep_stmt.Reset();
  ASSERT_FALSE(reset_after_fin.has_value());
  EXPECT_EQ(ErrorCode::Misuse, reset_after_fin.error().code());
  EXPECT_NE(std::string_view{reset_after_fin.error().message()}.find("finalized"),
            std::string_view::npos);

  // Automatic schema reprepare on a parameterized ReadStatement must preserve parameter_names
  // across repeated schema changes, Reset(), and Bind().
  const TemporaryFile copy("read_session_reprepare_params", JoinedIndexFixturePath());
  ReadSession rs = TakeValue(ReadSession::Open(copy.path().string()));
  ReadStatement param_stmt =
      PrepareStatement(rs, "SELECT id FROM key_rows WHERE id=:target_id LIMIT 1");
  ASSERT_EQ(1U, param_stmt.parameter_count());
  EXPECT_EQ(std::optional<std::string_view>{":target_id"}, param_stmt.parameter_name(1U));
  EXPECT_EQ(1U, param_stmt.parameter_index(":target_id"));
  RequireStatus(param_stmt.Bind(1U, SqlValue::Integer(1)));
  ASSERT_EQ(ReadStep::Row, TakeValue(param_stmt.Step()));
  EXPECT_EQ(1, IntegerValue(param_stmt.row()[0]));
  EXPECT_EQ(ReadStep::Done, TakeValue(param_stmt.Step()));
  RequireStatus(param_stmt.Reset());

  const auto bump_schema = [&](std::string_view ddl) {
    WriteSession writer = TakeValue(WriteSession::Open(copy.path().string()));
    auto prep = TakeValue(writer.Prepare(Utf8View{ddl}));
    ASSERT_TRUE(prep.statement.has_value());
    ASSERT_EQ(WriteStep::Done, TakeValue(prep.statement->Step()));
    RequireStatus(prep.statement->Finalize());
  };

  for (int bump = 1; bump <= 2; ++bump) {
    bump_schema("CREATE TABLE schema_bump_" + std::to_string(bump) + "(x INT);");
    ASSERT_EQ(ReadStep::Row, TakeValue(param_stmt.Step()));
    EXPECT_EQ(bump, IntegerValue(param_stmt.row()[0]));
    EXPECT_EQ(ReadStep::Done, TakeValue(param_stmt.Step()));
    EXPECT_EQ(1U, param_stmt.parameter_count());
    EXPECT_EQ(std::optional<std::string_view>{":target_id"}, param_stmt.parameter_name(1U));
    EXPECT_EQ(1U, param_stmt.parameter_index(":target_id"));
    RequireStatus(param_stmt.Reset());
    RequireStatus(param_stmt.Bind(1U, SqlValue::Integer(bump + 1)));
  }
  RequireStatus(param_stmt.Finalize());
}
}  // namespace
}  // namespace modern_sqlite
